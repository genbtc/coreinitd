#include "job.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "service_manager.h"
#include "dependency.h"
#include <strings.h>
#include <systemd/sd-event.h>
#include "event_loop.h"

int parse_sec_to_int(const char *str, int *out);

typedef enum { ITEM_PENDING, ITEM_RUNNING, ITEM_OK, ITEM_FAILED } ItemState;
typedef enum { TXN_START, TXN_STOP } TxnKind;

struct Txn;

typedef struct {
    Unit *unit;
    ItemState state;
    int broken;
    int root;
    char reason[160];
    struct Txn *txn;
    sd_event_source *timeout;     /* JobTimeoutSec= */
} Item;

typedef struct Txn {
    TxnKind kind;
    Item *items;
    size_t n;
    JobDone done;
    void *userdata;
    int pumping;
    int need_pump;
    int finished;
    struct Txn *next;
} Txn;

static Txn *txns = NULL;
static int observer_installed = 0;

static const char *uname(const Unit *u) { return u ? u->name : "<null>"; }

static int is_active_state(ItemState s) { return s == ITEM_PENDING || s == ITEM_RUNNING; }

/* A START item i must wait while something ordered before it is still pending or running. */
static int start_blocked(const Txn *t, size_t i) {
    for (size_t j = 0; j < t->n; j++)
        if (j != i && is_active_state(t->items[j].state) &&
            dependency_orders_before(t->items[j].unit, t->items[i].unit))
            return 1;
    return 0;
}

/* A STOP item i must wait for the items that start after it, and for its dependents. */
static int stop_blocked(const Txn *t, size_t i) {
    for (size_t j = 0; j < t->n; j++)
        if (j != i && is_active_state(t->items[j].state) &&
            (dependency_orders_before(t->items[i].unit, t->items[j].unit) ||
             dependency_depends_on(t->items[j].unit, t->items[i].unit)))
            return 1;
    return 0;
}

static int requires_failed(const Txn *t, size_t i) {
    const Unit *u = t->items[i].unit;
    size_t cursor = 0;
    char name[UNIT_VALUE_LEN];
    size_t count = 0;
    Unit *known = service_manager_units(&count);
    while (dependency_next_name(&u->requires, &cursor, name, sizeof(name))) {
        Unit *dep = dependency_find(known, count, name);
        for (size_t j = 0; dep && j < t->n; j++)
            if (t->items[j].unit == dep && t->items[j].state == ITEM_FAILED) {
                fprintf(stderr, "[job] Not starting %s: required unit %s failed to start\n", uname(u), name);
                return 1;
            }
    }
    return 0;
}

/* A target has no process: it is "running" once its start job reached it. */
static int unit_busy(const Unit *u) {
    return u->type == UNIT_TARGET ? u->target_active : service_manager_is_busy(u);
}

static int unit_is_up(const Unit *u) {
    return u->type == UNIT_TARGET ? u->target_active : service_manager_is_active(u);
}

/* Requisite=: the units must already be active; they are not started for us. */
static int requisite_failed(const Txn *t, size_t i) {
    const Unit *u = t->items[i].unit;
    size_t cursor = 0, count = 0;
    char name[UNIT_VALUE_LEN];
    Unit *known = service_manager_units(&count);
    while (dependency_next_name(&u->requisite, &cursor, name, sizeof(name))) {
        Unit *dep = dependency_find(known, count, name);
        if (!dep || !unit_is_up(dep)) {
            fprintf(stderr, "[job] Not starting %s: Requisite=%s is not active\n", uname(u), name);
            return 1;
        }
    }
    return 0;
}

static int names_unit(const UnitStringList *list, const Unit *target) {
    size_t count = 0, cursor = 0;
    char name[UNIT_VALUE_LEN];
    Unit *known = service_manager_units(&count);
    while (dependency_next_name(list, &cursor, name, sizeof(name))) {
        Unit *dep = dependency_find(known, count, name);
        if (dep == target)
            return 1;
    }
    return 0;
}

static int conflicts_with(const Unit *a, const Unit *b) {
    return a != b && (names_unit(&a->conflicts, b) || names_unit(&b->conflicts, a));
}

static int job_stop_noresult(Unit *unit);

/* Is something that needs `u` (Requires=/Wants=/BindsTo=/Requisite=) still up or being started? */
static int is_needed(const Unit *u, const Unit *gone) {
    size_t count = 0;
    Unit *known = service_manager_units(&count);
    for (size_t i = 0; known && i < count; i++) {
        Unit *r = &known[i];
        if (r == u || r == gone || !r->name[0] || (r->type != UNIT_SERVICE && r->type != UNIT_TARGET))
            continue;
        if (!unit_busy(r) && !job_unit_in_use(r))
            continue;
        if (names_unit(&r->requires, u) || names_unit(&r->wants, u) || names_unit(&r->binds_to, u) ||
            names_unit(&r->requisite, u))
            return 1;
    }
    return 0;
}

/* Reactions to a unit having stopped (or failed to start): BindsTo=, OnFailure=, StopWhenUnneeded=. */
static void unit_gone_hook(Unit *unit) {
    size_t count = 0;
    Unit *known = service_manager_units(&count);
    if (!known)
        return;

    for (size_t i = 0; i < count; i++) {
        Unit *b = &known[i];
        if (b == unit || !b->name[0] || (b->type != UNIT_SERVICE && b->type != UNIT_TARGET))
            continue;
        if (names_unit(&b->binds_to, unit) && unit_busy(b)) {
            fprintf(stderr, "[job] Stopping %s: BindsTo=%s went away\n", uname(b), uname(unit));
            job_stop_noresult(b);
        }
    }

    if (unit->type == UNIT_SERVICE && service_manager_is_failed(unit)) {
        size_t cursor = 0;
        char name[UNIT_VALUE_LEN];
        while (dependency_next_name(&unit->on_failure, &cursor, name, sizeof(name))) {
            Unit *h = dependency_find(known, count, name);
            if (!h || h == unit || unit_busy(h))
                continue;
            fprintf(stderr, "[job] %s failed; starting OnFailure=%s\n", uname(unit), name);
            job_start(&h, 1, NULL, NULL);
        }
    }

    /* things this unit pulled in that nobody needs any more */
    for (int pass = 0; pass < 4; pass++) {
        const UnitStringList *lists[4] = { &unit->requires, &unit->wants, &unit->binds_to, &unit->requisite };
        size_t cursor = 0;
        char name[UNIT_VALUE_LEN];
        Unit *dep = NULL;
        while (dependency_next_name(lists[pass], &cursor, name, sizeof(name))) {
            dep = dependency_find(known, count, name);
            if (dep && dep != unit && dep->stop_when_unneeded && unit_busy(dep) && !job_unit_in_use(dep) &&
                !is_needed(dep, unit)) {
                fprintf(stderr, "[job] Stopping %s: StopWhenUnneeded= and nothing needs it any more\n", uname(dep));
                job_stop_noresult(dep);
            }
        }
    }
}

static int on_job_timeout(sd_event_source *s, uint64_t usec, void *userdata);

static void arm_job_timeout(Item *it) {
    int sec = 0;
    if (!event || !it->unit->job_timeout_sec[0] || parse_sec_to_int(it->unit->job_timeout_sec, &sec) != 0 || sec <= 0)
        return;
    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0)
        return;
    if (sd_event_add_time(event, &it->timeout, CLOCK_MONOTONIC, now + (uint64_t)sec * 1000000, 0, on_job_timeout, it) < 0)
        it->timeout = NULL;
}

static void launch(Txn *t, size_t i) {
    Item *it = &t->items[i];
    it->state = ITEM_RUNNING;       /* before the call: the event may arrive synchronously */
    arm_job_timeout(it);

    if (it->unit->type == UNIT_TARGET) {
        it->unit->target_active = t->kind == TXN_START;
        fprintf(stderr, "[job] Target %s is now %s\n", uname(it->unit), it->unit->target_active ? "active" : "inactive");
        it->state = ITEM_OK;
        if (t->kind == TXN_STOP)
            unit_gone_hook(it->unit);
        return;
    }

    if (t->kind == TXN_START) {
        int r = service_manager_start(it->unit);
        if (it->state != ITEM_RUNNING)
            return;
        if (r == 1)
            it->state = ITEM_OK;
        else if (r < 0)
            it->state = ITEM_FAILED;
    } else {
        fprintf(stderr, "[job] Stopping %s\n", uname(it->unit));
        int r = service_manager_stop(it->unit);
        if (it->state != ITEM_RUNNING)
            return;
        if (r != 0)
            it->state = ITEM_OK;
    }
}

static void txn_free(Txn *t) {
    for (size_t i = 0; i < t->n; i++)
        if (t->items[i].timeout)
            sd_event_source_unref(t->items[i].timeout);
    free(t->items);
    free(t);
}

static void unlink_txn(Txn *t) {
    for (Txn **p = &txns; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            return;
        }
}

/* Advance one transaction as far as it can go. Re-entrant calls only flag a re-run. */
static void pump(Txn *t) {
    if (t->finished)
        return;
    if (t->pumping) {
        t->need_pump = 1;
        return;
    }
    t->pumping = 1;

    do {
        t->need_pump = 0;
        int running = 0, pending = 0, launched = 0;

        for (size_t i = 0; i < t->n; i++) {
            Item *it = &t->items[i];
            if (it->state != ITEM_PENDING)
                continue;

            if (t->kind == TXN_START) {
                if (it->broken) {
                    fprintf(stderr, "[job] Not starting %s: %s\n", uname(it->unit), it->reason);
                    it->state = ITEM_FAILED;
                    t->need_pump = 1;
                    continue;
                }
                if (requisite_failed(t, i)) {
                    it->state = ITEM_FAILED;
                    t->need_pump = 1;
                    continue;
                }
                if (requires_failed(t, i)) {
                    it->state = ITEM_FAILED;
                    t->need_pump = 1;
                    continue;
                }
                if (start_blocked(t, i))
                    continue;
            } else if (stop_blocked(t, i)) {
                continue;
            }

            launch(t, i);
            launched = 1;
            t->need_pump = 1;
        }

        for (size_t i = 0; i < t->n; i++) {
            if (t->items[i].state == ITEM_RUNNING) running++;
            if (t->items[i].state == ITEM_PENDING) pending++;
        }

        /* Ordering cycle (or similar deadlock): nothing runs and nothing could launch. */
        if (!launched && !running && pending && !t->need_pump) {
            for (size_t i = 0; i < t->n; i++)
                if (t->items[i].state == ITEM_PENDING) {
                    fprintf(stderr, "[job] Ordering deadlock; forcing %s\n", uname(t->items[i].unit));
                    launch(t, i);
                    t->need_pump = 1;
                    break;
                }
        }
    } while (t->need_pump);

    t->pumping = 0;

    for (size_t i = 0; i < t->n; i++)
        if (is_active_state(t->items[i].state))
            return;

    /* Done. */
    t->finished = 1;
    int ok = 1;
    for (size_t i = 0; i < t->n; i++) {
        if (t->kind == TXN_START ? (t->items[i].root && t->items[i].state != ITEM_OK)
                                 : t->items[i].state != ITEM_OK)
            ok = 0;
    }
    JobDone done = t->done;
    void *ud = t->userdata;
    unlink_txn(t);
    txn_free(t);
    if (done)
        done(ok, ud);
}

static void on_service_event(Unit *unit, ServiceEvent ev, void *userdata) {
    (void)userdata;
    for (Txn *t = txns; t; t = t->next) {
        for (size_t i = 0; i < t->n; i++) {
            Item *it = &t->items[i];
            if (it->unit != unit || it->state != ITEM_RUNNING)
                continue;
            if (t->kind == TXN_START)
                it->state = ev == SERVICE_EVENT_STARTED ? ITEM_OK : ITEM_FAILED;
            else if (ev == SERVICE_EVENT_STOPPED || ev == SERVICE_EVENT_START_FAILED)
                it->state = ITEM_OK;
        }
        t->need_pump = 1;
    }

    if (ev == SERVICE_EVENT_STOPPED || ev == SERVICE_EVENT_START_FAILED)
        unit_gone_hook(unit);

    /* Advance every transaction (a pump may complete and free the one being visited). */
    size_t cap = 0, ns = 0;
    for (Txn *t = txns; t; t = t->next)
        cap++;
    Txn **snapshot = cap ? malloc(cap * sizeof(*snapshot)) : NULL;
    if (cap && !snapshot) {
        fprintf(stderr, "[job] out of memory advancing %zu transactions\n", cap);
        return;
    }
    for (Txn *t = txns; t && ns < cap; t = t->next)
        snapshot[ns++] = t;
    for (size_t k = 0; k < ns; k++) {
        int alive = 0;
        for (Txn *t = txns; t; t = t->next)
            if (t == snapshot[k]) { alive = 1; break; }
        if (alive)
            pump(snapshot[k]);
    }
    free(snapshot);
}

static int on_job_timeout(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    Item *it = userdata;
    sd_event_source_unref(s);
    it->timeout = NULL;
    if (it->state == ITEM_RUNNING) {
        fprintf(stderr, "[job] Job for %s timed out (JobTimeoutSec=%s)\n", uname(it->unit), it->unit->job_timeout_sec);
        it->state = ITEM_FAILED;
        pump(it->txn);
    }
    return 0;
}

static void ensure_observer(void) {
    if (!observer_installed) {
        service_manager_set_observer(on_service_event, NULL);
        observer_installed = 1;
    }
}

static Txn *txn_new(TxnKind kind, size_t n, JobDone done, void *ud) {
    Txn *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->items = calloc(n ? n : 1, sizeof(Item));
    if (!t->items) {
        free(t);
        return NULL;
    }
    t->kind = kind;
    t->n = n;
    t->done = done;
    t->userdata = ud;
    return t;
}

static void txn_run(Txn *t) {
    for (size_t i = 0; i < t->n; i++)
        t->items[i].txn = t;
    t->next = txns;
    txns = t;
    pump(t);
}

int job_unit_in_use(const Unit *unit) {
    for (Txn *t = txns; t; t = t->next)
        for (size_t i = 0; i < t->n; i++)
            if (t->items[i].unit == unit)
                return 1;
    return 0;
}

int job_count(void) {
    int n = 0;
    for (Txn *t = txns; t; t = t->next)
        n++;
    return n;
}

static int job_start_nocheck(Unit *const *roots, size_t nroots, JobDone done, void *userdata) {
    if (!roots || nroots == 0)
        return -1;
    ensure_observer();

    size_t known_count = 0;
    Unit *known = service_manager_units(&known_count);

    if (!known) {                  /* no registry (unit tests): just the roots, in order */
        Txn *t = txn_new(TXN_START, nroots, done, userdata);
        if (!t)
            return -1;
        for (size_t i = 0; i < nroots; i++) {
            t->items[i].unit = roots[i];
            t->items[i].root = 1;
        }
        txn_run(t);
        return 0;
    }

    size_t n = 0;
    DependencyItem *plan = dependency_start_plan(known, known_count, roots, nroots, &n);
    if (!plan)
        return -1;

    Txn *t = txn_new(TXN_START, n, done, userdata);
    if (!t) {
        free(plan);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        t->items[i].unit = plan[i].unit;
        t->items[i].broken = plan[i].broken;
        snprintf(t->items[i].reason, sizeof(t->items[i].reason), "%s", plan[i].reason);
        for (size_t k = 0; k < nroots; k++)
            if (roots[k] == plan[i].unit)
                t->items[i].root = 1;
    }
    free(plan);
    txn_run(t);
    return 0;
}

static Txn *stop_txn_for(Unit *const *targets, size_t ntargets, int with_dependents,
                         JobDone done, void *ud);

typedef struct {
    Unit **roots;
    size_t nroots;
    JobDone done;
    void *userdata;
} ConflictCtx;

static void conflicts_stopped(int ok, void *ud) {
    ConflictCtx *cc = ud;
    (void)ok;
    int r = job_start_nocheck(cc->roots, cc->nroots, cc->done, cc->userdata);
    if (r < 0 && cc->done)
        cc->done(0, cc->userdata);
    free(cc->roots);
    free(cc);
}

/* Conflicts=: stop whatever conflicts with the start plan, then start. */
int job_start(Unit *const *roots, size_t nroots, JobDone done, void *userdata) {
    if (!roots || nroots == 0)
        return -1;
    size_t known_count = 0;
    Unit *known = service_manager_units(&known_count);
    if (!known)
        return job_start_nocheck(roots, nroots, done, userdata);

    size_t n = 0;
    DependencyItem *plan = dependency_start_plan(known, known_count, roots, nroots, &n);
    if (!plan)
        return -1;
    Unit **victims = calloc(known_count ? known_count : 1, sizeof(*victims));
    size_t nv = 0;
    int bad = !victims;
    for (size_t i = 0; victims && i < n; i++) {
        for (size_t k = 0; k < known_count; k++) {
            Unit *c = &known[k];
            if (!c->name[0] || !conflicts_with(plan[i].unit, c))
                continue;
            int in_plan = 0, dup = 0;
            for (size_t j = 0; j < n; j++)
                if (plan[j].unit == c) in_plan = 1;
            if (in_plan) {
                fprintf(stderr, "[job] Cannot start: %s conflicts with %s in the same transaction\n",
                        uname(plan[i].unit), uname(c));
                bad = 1;
                continue;
            }
            if (!unit_busy(c))
                continue;
            for (size_t v = 0; v < nv; v++)
                if (victims[v] == c) dup = 1;
            if (!dup)
                victims[nv++] = c;
        }
    }
    free(plan);
    if (bad || nv == 0) {
        free(victims);
        return bad ? -1 : job_start_nocheck(roots, nroots, done, userdata);
    }

    ensure_observer();
    ConflictCtx *cc = calloc(1, sizeof(*cc));
    Txn *t = cc ? stop_txn_for(victims, nv, 1, conflicts_stopped, cc) : NULL;
    free(victims);
    if (cc)
        cc->roots = malloc(nroots * sizeof(Unit *));
    if (!t || !cc || !cc->roots) {
        if (t) txn_free(t);
        if (cc) { free(cc->roots); free(cc); }
        return -1;
    }
    memcpy(cc->roots, roots, nroots * sizeof(Unit *));
    cc->nroots = nroots;
    cc->done = done;
    cc->userdata = userdata;
    for (size_t i = 0; i < nroots; i++)
        fprintf(stderr, "[job] Stopping conflicting units before starting %s\n", uname(roots[i]));
    txn_run(t);
    return 0;
}

static Txn *stop_txn_for(Unit *const *targets, size_t ntargets, int with_dependents,
                         JobDone done, void *ud) {
    size_t cap = ntargets;
    size_t known_count = 0;
    Unit *known = service_manager_units(&known_count);
    Unit ***dep_lists = NULL;
    size_t *dep_counts = NULL;

    if (with_dependents && known) {
        dep_lists = calloc(ntargets, sizeof(*dep_lists));
        dep_counts = calloc(ntargets, sizeof(*dep_counts));
        if (!dep_lists || !dep_counts) {
            free(dep_lists); free(dep_counts);
            return NULL;
        }
        for (size_t k = 0; k < ntargets; k++) {
            dep_lists[k] = dependency_dependents(known, known_count, targets[k], &dep_counts[k]);
            cap += dep_counts[k];
        }
    }

    Txn *t = txn_new(TXN_STOP, cap, done, ud);
    size_t n = 0;
    if (t) {
        for (size_t k = 0; k < ntargets; k++) {
            int dup = 0;
            for (size_t i = 0; i < n; i++)
                if (t->items[i].unit == targets[k]) dup = 1;
            if (!dup) { t->items[n].unit = targets[k]; t->items[n].root = 1; n++; }
            for (size_t d = 0; dep_lists && d < dep_counts[k]; d++) {
                Unit *u = dep_lists[k][d];
                dup = 0;
                for (size_t i = 0; i < n; i++)
                    if (t->items[i].unit == u) dup = 1;
                if (!dup && unit_busy(u)) {
                    t->items[n].unit = u;
                    n++;
                }
            }
        }
        t->n = n;
    }
    if (dep_lists)
        for (size_t k = 0; k < ntargets; k++)
            free(dep_lists[k]);
    free(dep_lists);
    free(dep_counts);
    return t;
}

static int job_stop_noresult(Unit *unit) {
    return job_stop(unit, NULL, NULL);
}

int job_stop(Unit *unit, JobDone done, void *userdata) {
    if (!unit)
        return -1;
    ensure_observer();
    Txn *t = stop_txn_for(&unit, 1, 1, done, userdata);
    if (!t)
        return -1;
    txn_run(t);
    return 0;
}

typedef struct {
    Unit **units;
    size_t n;
    JobDone done;
    void *userdata;
} RestartCtx;

static void restart_stopped(int ok, void *ud) {
    RestartCtx *rc = ud;
    JobDone done = rc->done;
    void *user = rc->userdata;
    Unit **units = rc->units;
    size_t n = rc->n;
    free(rc);

    (void)ok;
    int r = job_start(units, n, done, user);
    free(units);
    if (r < 0 && done)
        done(0, user);
}

int job_restart(Unit *unit, JobDone done, void *userdata) {
    if (!unit)
        return -1;
    ensure_observer();

    Txn *t = stop_txn_for(&unit, 1, 1, NULL, NULL);
    RestartCtx *rc = calloc(1, sizeof(*rc));
    if (!t || !rc) {
        free(rc);
        if (t) txn_free(t);
        return -1;
    }

    /* Restart the unit itself plus the dependents that were running. */
    rc->units = calloc(t->n ? t->n : 1, sizeof(Unit *));
    if (!rc->units) {
        free(rc);
        txn_free(t);
        return -1;
    }
    for (size_t i = 0; i < t->n; i++)
        rc->units[rc->n++] = t->items[i].unit;
    rc->done = done;
    rc->userdata = userdata;
    t->done = restart_stopped;
    t->userdata = rc;
    txn_run(t);
    return 0;
}

int job_stop_all(JobDone done, void *userdata) {
    ensure_observer();
    size_t count = 0;
    Unit *known = service_manager_units(&count);

    size_t n = 0;
    Unit **set = calloc(count ? count : 1, sizeof(*set));
    if (!set)
        return -1;
    for (size_t i = 0; known && i < count; i++)
        if ((known[i].type == UNIT_SERVICE || known[i].type == UNIT_TARGET) && unit_busy(&known[i]))
            set[n++] = &known[i];

    Txn *t = n ? txn_new(TXN_STOP, n, done, userdata) : NULL;
    if (!t) {
        free(set);
        if (n == 0 && done)
            done(1, userdata);
        return n == 0 ? 0 : -1;
    }
    for (size_t i = 0; i < n; i++)
        t->items[i].unit = set[i];
    free(set);
    txn_run(t);
    return 0;
}
