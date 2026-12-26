// timerd.c — Timer unit scheduling and service activation
// Integrated into the main sd-event loop (not a separate daemon)
//
// A timer has a list of triggers: OnCalendar= (wall clock), OnActiveSec= (after the timer started),
// OnBootSec=/OnStartupSec= (after coreinitd started; coreinitd is not necessarily the init system, so
// "boot" means "this manager"), OnUnitActiveSec=/OnUnitInactiveSec= (after the triggered service last
// became active/inactive, or after the timer started if it never ran). The next elapse is the earliest
// of them; when it passes the service is started and the next one is computed.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "timerd.h"
#include "calendar.h"
#include "service_manager.h"
#include "job.h"

#define USEC_PER_SEC 1000000ULL
#define MAX_TIMERS 64
#define MAX_ENTRIES 32
#define RESYNC_USEC (3600ULL * USEC_PER_SEC)   /* re-evaluate calendar timers at least hourly (clock changes) */

typedef enum { E_ACTIVE, E_BOOT, E_STARTUP, E_UNIT_ACTIVE, E_UNIT_INACTIVE, E_CALENDAR } EntryKind;

typedef struct {
    EntryKind kind;
    uint64_t usec;              /* relative triggers */
    CalendarSpec cal;           /* E_CALENDAR */
    int done;                   /* one-shot relative trigger already elapsed */
} Entry;

typedef struct {
    Unit *timer_unit;
    Unit *service;
    Entry entries[MAX_ENTRIES];
    int n;
    uint64_t start_mono;        /* when the timer was started (monotonic usec) */
    uint64_t last_active;       /* the service last became active (monotonic usec), 0 = never */
    uint64_t last_inactive;     /* ... inactive */
    uint64_t last_trigger_mono; /* when this timer last fired, 0 = never */
    time_t last_trigger_real;   /* ... wall clock seconds */
    time_t armed_real;          /* wall clock target of the armed calendar entry, 0 = none */
    int catchup_pending;        /* Persistent=: a calendar elapse was missed while we were down */
    int resync_only;            /* the armed wake-up is just a clock re-evaluation */
    int persistent;
    uint64_t accuracy_usec;
    uint64_t random_delay_usec;
    int fixed_random_delay;
    sd_event_source *source;
} TimerContext;

static Unit *all_units = NULL;
static size_t unit_total = 0;

static const char *unit_basename(const char *name) {
    const char *slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

static TimerContext *timer_contexts[MAX_TIMERS];
static size_t timer_count_total = 0;
static int exit_after_fires = 0;
static int observed_fires = 0;
static int observer_installed = 0;

void timerd_exit_after_fires(int fires) {
    exit_after_fires = fires > 0 ? fires : 0;
    observed_fires = 0;
}

static uint64_t mono_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * USEC_PER_SEC + (uint64_t)ts.tv_nsec / 1000;
}

static uint64_t real_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * USEC_PER_SEC + (uint64_t)ts.tv_nsec / 1000;
}

/**
 * find_service_for_timer() - Locate the service unit triggered by a timer
 *
 * Tries explicit Unit= first, then falls back to implicit basename matching:
 * for "foo.timer", looks for "foo.service".
 */
static Unit *find_service_for_timer(Unit *timer_unit, Unit *units, size_t count) {
    if (!timer_unit) return NULL;

    // Unit names are stored as paths, so compare against both the full name and its basename.
    if (strlen(timer_unit->timer_unit) > 0) {
        fprintf(stderr, "[timerd] Looking for explicit timer target Unit=%s for %s\n",
                timer_unit->timer_unit, timer_unit->name);
        for (size_t i = 0; i < count; i++) {
            if (units[i].type != UNIT_SERVICE)
                continue;

            if (strcmp(units[i].name, timer_unit->timer_unit) == 0 ||
                strcmp(unit_basename(units[i].name), timer_unit->timer_unit) == 0) {
                fprintf(stderr, "[timerd] Matched timer %s to explicit service %s\n",
                        timer_unit->name, units[i].name);
                return &units[i];
            }
        }
    }

    char expected[128];
    snprintf(expected, sizeof(expected), "%s", unit_basename(timer_unit->name));

    char *ext = strstr(expected, ".timer");
    if (ext) *ext = '\0';
    strncat(expected, ".service", sizeof(expected) - strlen(expected) - 1);

    fprintf(stderr, "[timerd] Looking for implicit timer target %s for %s\n",
            expected, timer_unit->name);

    for (size_t i = 0; i < count; i++) {
        if (units[i].type == UNIT_SERVICE &&
            strcmp(unit_basename(units[i].name), expected) == 0) {
            fprintf(stderr, "[timerd] Matched timer %s to implicit service %s\n",
                    timer_unit->name, units[i].name);
            return &units[i];
        }
    }

    return NULL;
}

/* ---- Persistent= stamp files ------------------------------------------------------------------ */

static int stamp_path(const TimerContext *ctx, char *out, size_t len) {
    const char *prefix = getenv("COREINITD_DIR_PREFIX");
    char base[512];
    if (prefix && *prefix)
        snprintf(base, sizeof(base), "%s/var/lib", prefix);
    else if (geteuid() == 0)
        snprintf(base, sizeof(base), "/var/lib");
    else {
        const char *x = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
        if (x && *x)
            snprintf(base, sizeof(base), "%s", x);
        else if (home && *home)
            snprintf(base, sizeof(base), "%s/.local/state", home);
        else
            return -1;
    }
    return snprintf(out, len, "%s/coreinitd/timers/%s.stamp", base, unit_basename(ctx->timer_unit->name)) < (int)len ? 0 : -1;
}

static void stamp_write(const TimerContext *ctx, time_t when) {
    char path[640], tmp[660];
    if (stamp_path(ctx, path, sizeof(path)) < 0)
        return;
    for (char *p = path + 1; (p = strchr(p, '/')); *p++ = '/') {
        *p = '\0';
        mkdir(path, 0755);
        *p = '/';
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        fprintf(stderr, "[timerd] Cannot write %s: %s\n", tmp, strerror(errno));
        return;
    }
    fprintf(f, "%lld\n", (long long)when);
    if (fclose(f) != 0 || rename(tmp, path) != 0)
        fprintf(stderr, "[timerd] Cannot save %s: %s\n", path, strerror(errno));
}

static int stamp_read(const TimerContext *ctx, time_t *when) {
    char path[640];
    if (stamp_path(ctx, path, sizeof(path)) < 0)
        return -1;
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    long long v = 0;
    int ok = fscanf(f, "%lld", &v) == 1 && v > 0;
    fclose(f);
    if (!ok)
        return -1;
    *when = (time_t)v;
    return 0;
}

/* ---- scheduling ------------------------------------------------------------------------------- */

/* The next elapse in monotonic usec, UINT64_MAX if nothing is left. */
static uint64_t next_elapse(TimerContext *ctx, uint64_t now_m, uint64_t now_r_usec, int *is_calendar) {
    uint64_t best = UINT64_MAX;
    time_t now_s = (time_t)(now_r_usec / USEC_PER_SEC);
    ctx->armed_real = 0;
    *is_calendar = 0;

    for (int i = 0; i < ctx->n; i++) {
        Entry *e = &ctx->entries[i];
        uint64_t elapse;

        switch (e->kind) {
        case E_ACTIVE:
        case E_BOOT:
        case E_STARTUP:
            if (e->done)
                continue;
            elapse = ctx->start_mono + e->usec;
            break;
        case E_UNIT_ACTIVE:
            elapse = (ctx->last_active ? ctx->last_active : ctx->start_mono) + e->usec;
            if (ctx->last_trigger_mono && elapse <= ctx->last_trigger_mono)
                continue;
            break;
        case E_UNIT_INACTIVE:
            if (ctx->last_inactive)
                elapse = ctx->last_inactive + e->usec;
            else if (!ctx->last_active)
                elapse = ctx->start_mono + e->usec;     /* never ran: count from the timer start */
            else
                continue;                               /* running now: wait until it stops */
            if (ctx->last_trigger_mono && elapse <= ctx->last_trigger_mono)
                continue;
            break;
        case E_CALENDAR: {
            time_t after = ctx->last_trigger_real;
            if (!ctx->catchup_pending && after < now_s)
                after = now_s;
            time_t next;
            if (calendar_next(&e->cal, after, &next) < 0)
                continue;
            uint64_t target_r = (uint64_t)next * USEC_PER_SEC;
            elapse = target_r > now_r_usec ? now_m + (target_r - now_r_usec) : now_m;
            if (elapse < best) {
                ctx->armed_real = next;
                *is_calendar = 1;
            }
            break;
        }
        default:
            continue;
        }
        if (elapse < best) {
            best = elapse;
            if (e->kind != E_CALENDAR)
                *is_calendar = 0;
        }
    }
    return best;
}

static int on_timer_event(sd_event_source *s, uint64_t usec, void *userdata);

static void arm(TimerContext *ctx) {
    uint64_t now_m = mono_usec(), now_r = real_usec();
    int is_cal;
    uint64_t when = next_elapse(ctx, now_m, now_r, &is_cal);

    ctx->resync_only = 0;
    if (when == UINT64_MAX) {
        if (ctx->source)
            sd_event_source_set_enabled(ctx->source, SD_EVENT_OFF);
        return;
    }
    if (ctx->random_delay_usec) {
        uint64_t r = ctx->fixed_random_delay ? (uint64_t)(unsigned char)unit_basename(ctx->timer_unit->name)[0] * 7919u
                                             : (uint64_t)random();
        when += r % (ctx->random_delay_usec + 1);
    }
    if (when < now_m)
        when = now_m;
    if (is_cal && when - now_m > RESYNC_USEC) {
        when = now_m + RESYNC_USEC;
        ctx->resync_only = 1;
    }
    if (ctx->source) {
        sd_event_source_set_time(ctx->source, when);
        sd_event_source_set_time_accuracy(ctx->source, ctx->accuracy_usec);
        sd_event_source_set_enabled(ctx->source, SD_EVENT_ONESHOT);
    }
    fprintf(stderr, "[timerd] Rescheduled %s for %" PRIu64 " usec from now\n",
            ctx->timer_unit->name, when - now_m);
}

static int on_timer_event(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    TimerContext *ctx = userdata;
    Unit *timer_unit = ctx->timer_unit;
    uint64_t now_m = mono_usec(), now_r = real_usec();

    if (ctx->resync_only) {                 /* only a periodic look at the wall clock */
        arm(ctx);
        return 0;
    }

    observed_fires++;
    fprintf(stderr, "[timerd] Timer fired: %s (fire %d)\n", timer_unit->name, observed_fires);

    for (int i = 0; i < ctx->n; i++) {
        Entry *e = &ctx->entries[i];
        if ((e->kind == E_ACTIVE || e->kind == E_BOOT || e->kind == E_STARTUP) &&
            ctx->start_mono + e->usec <= now_m)
            e->done = 1;
    }
    ctx->last_trigger_mono = now_m;
    ctx->last_trigger_real = (time_t)(now_r / USEC_PER_SEC);
    if (ctx->armed_real > ctx->last_trigger_real)
        ctx->last_trigger_real = ctx->armed_real;
    ctx->catchup_pending = 0;
    if (ctx->persistent)
        stamp_write(ctx, ctx->last_trigger_real);

    if (!ctx->service)
        ctx->service = find_service_for_timer(timer_unit, all_units, unit_total);
    if (ctx->service) {
        fprintf(stderr, "[timerd] Triggering service %s from timer %s\n",
                ctx->service->name, timer_unit->name);
        job_start(&ctx->service, 1, NULL, NULL);
    } else {
        fprintf(stderr, "[timerd] Warning: No matching service found for timer %s\n",
                timer_unit->name);
    }

    arm(ctx);
    if (ctx->source && sd_event_source_get_enabled(ctx->source, NULL) <= 0)
        fprintf(stderr, "[timerd] Timer %s will not recur (nothing left to elapse)\n", timer_unit->name);

    if (exit_after_fires > 0 && observed_fires >= exit_after_fires) {
        fprintf(stderr, "[timerd] Observed %d timer fire(s), leaving event loop\n", observed_fires);
        return sd_event_exit(sd_event_source_get_event(s), 0);
    }
    return 0;
}

/* The triggered service changed state: OnUnitActiveSec=/OnUnitInactiveSec= count from there. */
static void on_service_event(Unit *unit, ServiceEvent event, void *userdata) {
    (void)userdata;
    if (event == SERVICE_EVENT_START_FAILED)
        return;
    for (size_t i = 0; i < timer_count_total; i++) {
        TimerContext *ctx = timer_contexts[i];
        if (!ctx || ctx->service != unit)
            continue;
        int relevant = 0;
        for (int k = 0; k < ctx->n; k++)
            if (ctx->entries[k].kind == E_UNIT_ACTIVE || ctx->entries[k].kind == E_UNIT_INACTIVE)
                relevant = 1;
        if (!relevant)
            continue;
        if (event == SERVICE_EVENT_STARTED)
            ctx->last_active = mono_usec();
        else if (event == SERVICE_EVENT_STOPPED)
            ctx->last_inactive = mono_usec();
        arm(ctx);
    }
}

static void add_relative(TimerContext *ctx, const UnitStringList *list, EntryKind kind, const char *key) {
    for (size_t i = 0; i < list->count; i++) {
        uint64_t usec;
        if (parse_timespan_usec(list->values[i], &usec) < 0 || usec == UINT64_MAX) {
            fprintf(stderr, "[timerd] %s: ignoring invalid %s=%s\n", ctx->timer_unit->name, key, list->values[i]);
            continue;
        }
        if (ctx->n >= MAX_ENTRIES)
            return;
        ctx->entries[ctx->n++] = (Entry){ .kind = kind, .usec = usec };
    }
}

static int load_entries(TimerContext *ctx, const Unit *u) {
    add_relative(ctx, &u->on_active, E_ACTIVE, "OnActiveSec");
    add_relative(ctx, &u->on_boot, E_BOOT, "OnBootSec");
    add_relative(ctx, &u->on_startup, E_STARTUP, "OnStartupSec");
    add_relative(ctx, &u->on_unit_active, E_UNIT_ACTIVE, "OnUnitActiveSec");
    add_relative(ctx, &u->on_unit_inactive, E_UNIT_INACTIVE, "OnUnitInactiveSec");
    for (size_t i = 0; i < u->on_calendar.count; i++) {
        Entry e = { .kind = E_CALENDAR };
        if (calendar_parse(u->on_calendar.values[i], &e.cal) < 0) {
            fprintf(stderr, "[timerd] %s: ignoring invalid OnCalendar=%s\n", u->name, u->on_calendar.values[i]);
            continue;
        }
        if (ctx->n < MAX_ENTRIES)
            ctx->entries[ctx->n++] = e;
    }
    return ctx->n;
}

/**
 * timerd_start() - Initialize and schedule all .timer units
 * See header file for full documentation.
 */
static sd_event *timer_event = NULL;

static int timer_slot(void) {
    for (size_t i = 0; i < timer_count_total; i++)
        if (!timer_contexts[i])
            return (int)i;
    return -1;
}

int timerd_is_active(const Unit *u) {
    for (size_t i = 0; i < timer_count_total; i++)
        if (timer_contexts[i] && timer_contexts[i]->timer_unit == u)
            return 1;
    return 0;
}

/* Schedule one timer unit. Returns 1 if it is now active, 0 if it has nothing to schedule (or already runs). */
int timerd_start_unit(Unit *u) {
    if (!u || u->type != UNIT_TIMER || !timer_event || timerd_is_active(u))
        return 0;
    int slot = timer_slot();
    if (slot < 0) {
        if (timer_count_total >= MAX_TIMERS) {
            fprintf(stderr, "[timerd] Too many timers; ignoring %s\n", u->name);
            return 0;
        }
        slot = (int)timer_count_total;
    }
    TimerContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        fprintf(stderr, "[timerd] Failed to allocate timer context\n");
        return -1;
    }
    ctx->timer_unit = u;
    ctx->start_mono = mono_usec();
    ctx->persistent = u->persistent;
    ctx->accuracy_usec = 100000;    /* systemd defaults to 1min; coreinitd keeps timers prompt */
    ctx->fixed_random_delay = u->fixed_random_delay;

    uint64_t v;
    if (u->accuracy_sec[0]) {
        if (parse_timespan_usec(u->accuracy_sec, &v) == 0 && v > 0 && v != UINT64_MAX)
        ctx->accuracy_usec = v;
        else
        fprintf(stderr, "[timerd] %s: ignoring invalid AccuracySec=%s\n", u->name, u->accuracy_sec);
    }
    if (u->randomized_delay_sec[0]) {
        if (parse_timespan_usec(u->randomized_delay_sec, &v) == 0 && v != UINT64_MAX)
        ctx->random_delay_usec = v;
        else
        fprintf(stderr, "[timerd] %s: ignoring invalid RandomizedDelaySec=%s\n", u->name, u->randomized_delay_sec);
    }
    if (u->wake_system)
        fprintf(stderr, "[timerd] %s: WakeSystem= is not supported and is ignored\n", u->name);

    if (load_entries(ctx, u) == 0) {
        fprintf(stderr, "[timerd] Skipping %s (no valid On*Sec= or OnCalendar= trigger)\n", u->name);
        free(ctx);
        return 0;
    }

    ctx->service = find_service_for_timer(u, all_units, unit_total);
    if (!ctx->service)
        fprintf(stderr, "[timerd] Warning: %s has no associated service unit\n", u->name);

    if (ctx->persistent) {
        time_t stamp;
        if (stamp_read(ctx, &stamp) == 0) {
        ctx->last_trigger_real = stamp;
        ctx->catchup_pending = 1;
        /* only a catch-up if a calendar elapse fell between the stamp and now */
        int missed = 0;
        time_t now_s = (time_t)(real_usec() / USEC_PER_SEC);
        for (int k = 0; k < ctx->n; k++) {
            time_t next;
            if (ctx->entries[k].kind == E_CALENDAR && calendar_next(&ctx->entries[k].cal, stamp, &next) == 0 &&
            next <= now_s)
            missed = 1;
        }
        if (!missed) {
            ctx->catchup_pending = 0;
            ctx->last_trigger_real = 0;
        } else
            fprintf(stderr, "[timerd] %s: Persistent= catching up on a missed elapse\n", u->name);
        }
    }

    int r = sd_event_add_time(timer_event, &ctx->source, CLOCK_MONOTONIC, mono_usec() + RESYNC_USEC,
                  ctx->accuracy_usec, on_timer_event, ctx);
    if (r < 0) {
        fprintf(stderr, "[timerd] Failed to schedule timer %s: %s\n", u->name, strerror(-r));
        free(ctx);
        return 0;
    }
    sd_event_source_set_enabled(ctx->source, SD_EVENT_OFF);

    timer_contexts[slot] = ctx;
    if ((size_t)slot == timer_count_total)
        timer_count_total++;
    arm(ctx);

    if (!observer_installed) {
        service_manager_add_observer(on_service_event, NULL);
        observer_installed = 1;
    }
    return 1;
}

/* Cancel one timer unit. Returns 1 if it was active. */
int timerd_stop_unit(Unit *u) {
    for (size_t i = 0; i < timer_count_total; i++) {
        if (timer_contexts[i] && timer_contexts[i]->timer_unit == u) {
            sd_event_source_unref(timer_contexts[i]->source);
            free(timer_contexts[i]);
            timer_contexts[i] = NULL;
            fprintf(stderr, "[timerd] Stopped %s\n", u->name);
            return 1;
        }
    }
    return 0;
}

int timerd_start(sd_event *event, Unit *units, size_t count) {
    if (!event || !units || count == 0) {
        fprintf(stderr, "[timerd] Invalid arguments to timerd_start\n");
        return -1;
    }

    all_units = units;
    unit_total = count;
    timer_event = event;
    srandom((unsigned)(getpid() ^ (unsigned)time(NULL)));

    int timer_count = 0;
    for (size_t i = 0; i < count; i++)
        if (units[i].name[0])
            timer_count += timerd_start_unit(&units[i]);

    fprintf(stderr, "[timerd] Initialized %d timer unit(s)\n", timer_count);
    return 0;
}

/**
 * timerd_stop() - Unregister and clean up all active timers
 */
int timerd_stop(sd_event *event) {
    if (!event) {
        fprintf(stderr, "[timerd] Invalid event pointer to timerd_stop\n");
        return -1;
    }

    if (timer_count_total == 0) {
        fprintf(stderr, "[timerd] No timers to stop\n");
        return 0;
    }

    fprintf(stderr, "[timerd] Stopping %zu timer(s)...\n", timer_count_total);

    for (size_t i = 0; i < timer_count_total; i++) {
        if (timer_contexts[i]) {
            sd_event_source_unref(timer_contexts[i]->source);
            free(timer_contexts[i]);
            timer_contexts[i] = NULL;
        }
    }

    timer_count_total = 0;
    exit_after_fires = 0;
    observed_fires = 0;
    all_units = NULL;
    unit_total = 0;
    timer_event = NULL;

    fprintf(stderr, "[timerd] All timers stopped and cleaned up\n");
    return 0;
}
