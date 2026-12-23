#include "dependency.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <ctype.h>

#define NAME_CURSOR_SCALE 4096   /* > UNIT_VALUE_LEN, so (value index, offset) packs into one size_t */

typedef struct { size_t from, to; } Edge;

static const char *base_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void oom(const char *what) {
    fprintf(stderr, "[dependency] Out of memory while %s\n", what);
}

/* calloc with an overflow check on the element count. */
static void *alloc_array(size_t n, size_t size) {
    if (size != 0 && n > SIZE_MAX / size)
        return NULL;
    return calloc(n ? n : 1, size);
}

int dependency_is_target(const char *name) {
    size_t len = name ? strlen(name) : 0;
    return len > 7 && strcmp(name + len - 7, ".target") == 0;
}

/* Does unit `u` have the file name `name` (suffix-less names mean .service)? */
static int name_matches(const Unit *u, const char *name) {
    const char *base = base_of(u->name);
    if (strcmp(base, name) == 0)
        return 1;
    if (!strchr(name, '.')) {
        size_t n = strlen(name);
        return strncmp(base, name, n) == 0 && strcmp(base + n, ".service") == 0;
    }
    return 0;
}

static DependencyInstantiator instantiator = NULL;

void dependency_set_instantiator(DependencyInstantiator fn) {
    instantiator = fn;
}

Unit *dependency_find(Unit *units, size_t count, const char *name) {
    if (!units || !name || !*name)
        return NULL;
    for (size_t i = 0; i < count; i++)
        if (units[i].name[0] && name_matches(&units[i], name))
            return &units[i];
    /* foo@bar.service: create the instance from the template foo@.service on demand */
    if (instantiator && strchr(name, '@'))
        return instantiator(name);
    return NULL;
}

static int list_names(const UnitStringList *list, const Unit *u) {
    size_t cursor = 0;
    char name[UNIT_VALUE_LEN];
    while (dependency_next_name(list, &cursor, name, sizeof(name)))
        if (name_matches(u, name))
            return 1;
    return 0;
}

int dependency_orders_before(const Unit *first, const Unit *second) {
    if (!first || !second || first == second)
        return 0;
    /* A target is reached only after the units it requires/wants. */
    if (second->type == UNIT_TARGET && (list_names(&second->requires, first) || list_names(&second->wants, first)))
        return 1;
    return list_names(&second->after, first) || list_names(&first->before, second);
}

int dependency_depends_on(const Unit *unit, const Unit *target) {
    if (!unit || !target || unit == target)
        return 0;
    return list_names(&unit->requires, target) || list_names(&unit->requisite, target) ||
           list_names(&unit->part_of, target);
}

int dependency_next_name(const UnitStringList *list, size_t *cursor, char *name, size_t name_len) {
    if (!list || !cursor || !name || name_len == 0)
        return 0;

    size_t idx = *cursor / NAME_CURSOR_SCALE, off = *cursor % NAME_CURSOR_SCALE;
    size_t count = list->count < UNIT_LIST_MAX ? list->count : UNIT_LIST_MAX;

    while (idx < count) {
        const char *v = list->values[idx];
        size_t vl = strnlen(v, UNIT_VALUE_LEN);
        while (off < vl && isspace((unsigned char)v[off])) off++;
        if (off >= vl) { idx++; off = 0; continue; }
        size_t start = off;
        while (off < vl && !isspace((unsigned char)v[off])) off++;
        size_t n = off - start;
        if (n >= name_len) n = name_len - 1;
        memcpy(name, v + start, n);
        name[n] = '\0';
        *cursor = idx * NAME_CURSOR_SCALE + off;
        return 1;
    }
    return 0;
}

/* Index of the first member of set[0..n) that `name` refers to, or -1. */
static long resolve_in_set(Unit *const *set, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++)
        if (name_matches(set[i], name))
            return (long)i;
    return -1;
}

static long index_of(Unit *const *set, size_t n, const Unit *u) {
    for (size_t i = 0; i < n; i++)
        if (set[i] == u) return (long)i;
    return -1;
}

static int add_edge(Edge **edges, size_t *n, size_t *cap, size_t from, size_t to) {
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        if (ncap < *cap || ncap > SIZE_MAX / sizeof(Edge))
            return -1;
        Edge *e = realloc(*edges, ncap * sizeof(Edge));
        if (!e)
            return -1;
        *edges = e;
        *cap = ncap;
    }
    (*edges)[(*n)++] = (Edge){ from, to };
    return 0;
}

int dependency_sort(Unit *const *set, size_t n, Unit **out, size_t *level) {
    if (n == 0)
        return 0;
    if (!set || !out)
        return -1;

    Edge *edges = NULL;
    size_t nedges = 0, edge_cap = 0;
    size_t *indeg = alloc_array(n, sizeof(*indeg));
    size_t *head = alloc_array(n + 1, sizeof(*head));      /* CSR offsets into `succ` */
    size_t *lvl = alloc_array(n, sizeof(*lvl));
    unsigned char *done = alloc_array(n, 1);
    size_t *succ = NULL;
    int cycle = 0, rc = 0;

    if (!indeg || !head || !lvl || !done) {
        oom("ordering units");
        rc = -1;
        goto out;
    }

    /* edge a -> b: a must start before b */
    for (size_t i = 0; i < n && rc == 0; i++) {
        for (int pass = 0; pass < 2 && rc == 0; pass++) {
            const UnitStringList *list = pass ? &set[i]->before : &set[i]->after;
            size_t cursor = 0;
            char name[UNIT_VALUE_LEN];
            while (dependency_next_name(list, &cursor, name, sizeof(name))) {
                long j = resolve_in_set(set, n, name);
                if (j < 0 || (size_t)j == i)
                    continue;
                if (add_edge(&edges, &nedges, &edge_cap, pass ? i : (size_t)j, pass ? (size_t)j : i) != 0) {
                    oom("collecting ordering edges");
                    rc = -1;
                    break;
                }
            }
        }
    }
    /* A target comes after every member of the set it requires or wants. */
    for (size_t i = 0; i < n && rc == 0; i++) {
        if (set[i]->type != UNIT_TARGET)
            continue;
        for (int pass = 0; pass < 2 && rc == 0; pass++) {
            const UnitStringList *list = pass ? &set[i]->wants : &set[i]->requires;
            size_t cursor = 0;
            char name[UNIT_VALUE_LEN];
            while (dependency_next_name(list, &cursor, name, sizeof(name))) {
                long j = resolve_in_set(set, n, name);
                if (j < 0 || (size_t)j == i)
                    continue;
                if (add_edge(&edges, &nedges, &edge_cap, (size_t)j, i) != 0) {
                    oom("collecting ordering edges");
                    rc = -1;
                    break;
                }
            }
        }
    }
    if (rc != 0)
        goto out;

    succ = alloc_array(nedges, sizeof(*succ));
    if (!succ) {
        oom("ordering units");
        rc = -1;
        goto out;
    }
    for (size_t e = 0; e < nedges; e++) {
        head[edges[e].from + 1]++;
        indeg[edges[e].to]++;
    }
    for (size_t i = 0; i < n; i++)
        head[i + 1] += head[i];
    {
        size_t *fill = alloc_array(n, sizeof(*fill));
        if (!fill) {
            oom("ordering units");
            rc = -1;
            goto out;
        }
        for (size_t e = 0; e < nedges; e++)
            succ[head[edges[e].from] + fill[edges[e].from]++] = edges[e].to;
        free(fill);
    }

    for (size_t emitted = 0; emitted < n; emitted++) {
        size_t pick = n;
        for (size_t i = 0; i < n; i++)
            if (!done[i] && indeg[i] == 0) { pick = i; break; }
        if (pick == n) {
            /* Cycle: take the first unfinished unit in file order and carry on. */
            cycle = 1;
            for (size_t i = 0; i < n; i++)
                if (!done[i]) { pick = i; break; }
            fprintf(stderr, "[dependency] Ordering cycle involving %s; ignoring its After=/Before= constraints\n",
                    base_of(set[pick]->name));
        }
        done[pick] = 1;
        for (size_t k = head[pick]; k < head[pick + 1]; k++) {
            size_t to = succ[k];
            if (indeg[to] > 0)
                indeg[to]--;
            if (lvl[to] < lvl[pick] + 1)
                lvl[to] = lvl[pick] + 1;
        }
        out[emitted] = set[pick];
        if (level)
            level[emitted] = lvl[pick];
    }
    rc = cycle;

out:
    free(edges);
    free(indeg);
    free(head);
    free(lvl);
    free(done);
    free(succ);
    return rc;
}

static int add_unique(Unit **set, size_t *n, Unit *u) {
    for (size_t i = 0; i < *n; i++)
        if (set[i] == u) return 0;
    set[(*n)++] = u;    /* capacity is count + nroots, an upper bound on distinct units */
    return 1;
}

DependencyItem *dependency_start_plan(Unit *units, size_t count, Unit *const *roots, size_t nroots,
                                      size_t *n_out) {
    if (n_out)
        *n_out = 0;
    if (!units || !roots || nroots == 0 || !n_out)
        return NULL;
    if (count > SIZE_MAX - nroots) {
        oom("planning start order");
        return NULL;
    }

    size_t cap = count + nroots;
    Unit **set = alloc_array(cap, sizeof(*set));
    Unit **sorted = alloc_array(cap, sizeof(*sorted));
    unsigned char *broken = alloc_array(cap, 1);
    char (*reason)[160] = alloc_array(cap, sizeof(*reason));
    DependencyItem *plan = NULL;
    size_t n = 0;

    if (!set || !sorted || !broken || !reason) {
        oom("planning start order");
        goto out;
    }

    for (size_t i = 0; i < nroots; i++)
        if (roots[i])
            add_unique(set, &n, roots[i]);

    /* Pull in the Requires=/Wants= closure (services and targets; sockets/timers set themselves up). */
    for (size_t i = 0; i < n; i++) {
        Unit *u = set[i];
        for (int strong = 1; strong >= 0; strong--) {
            const UnitStringList *list = strong ? &u->requires : &u->wants;
            size_t cursor = 0;
            char name[UNIT_VALUE_LEN];
            while (dependency_next_name(list, &cursor, name, sizeof(name))) {
                Unit *dep = dependency_find(units, count, name);
                if (!dep && dependency_is_target(name))
                    continue;           /* a target nobody defined: ignored, like a missing optional target */
                if (!dep) {
                    fprintf(stderr, "[dependency] %s=%s of %s: no such unit%s\n",
                            strong ? "Requires" : "Wants", name, base_of(u->name),
                            strong ? " (unit will not start)" : " (ignored)");
                    if (strong && !broken[i]) {
                        broken[i] = 1;
                        snprintf(reason[i], sizeof(reason[i]), "Requires=%.100s: no such unit", name);
                    }
                    continue;
                }
                if (dep != u && (dep->type == UNIT_SERVICE || dep->type == UNIT_TARGET))
                    add_unique(set, &n, dep);
            }
        }
    }

    /* Propagate brokenness: anything that Requires= a broken unit is broken too. */
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t i = 0; i < n; i++) {
            if (broken[i]) continue;
            size_t cursor = 0;
            char name[UNIT_VALUE_LEN];
            while (dependency_next_name(&set[i]->requires, &cursor, name, sizeof(name))) {
                Unit *dep = dependency_find(units, count, name);
                long di = dep ? index_of(set, n, dep) : -1;
                if (di >= 0 && broken[di]) {
                    broken[i] = 1;
                    changed = 1;
                    snprintf(reason[i], sizeof(reason[i]), "Requires=%.100s which cannot start", name);
                    break;
                }
            }
        }
    }

    if (dependency_sort(set, n, sorted, NULL) < 0)
        goto out;

    plan = alloc_array(n, sizeof(*plan));
    if (!plan) {
        oom("planning start order");
        goto out;
    }
    for (size_t i = 0; i < n; i++) {
        long si = index_of(set, n, sorted[i]);
        plan[i].unit = sorted[i];
        plan[i].broken = si >= 0 ? broken[si] : 0;
        snprintf(plan[i].reason, sizeof(plan[i].reason), "%s", si >= 0 ? reason[si] : "");
    }
    *n_out = n;

out:
    free(set);
    free(sorted);
    free(broken);
    free(reason);
    return plan;
}

Unit **dependency_dependents(Unit *units, size_t count, const Unit *target, size_t *n_out) {
    if (n_out)
        *n_out = 0;
    if (!units || !target || !n_out || count == 0)
        return NULL;

    Unit **out = alloc_array(count, sizeof(*out));      /* doubles as the BFS queue */
    unsigned char *seen = alloc_array(count, 1);
    if (!out || !seen) {
        oom("collecting dependents");
        free(out);
        free(seen);
        return NULL;
    }

    size_t n = 0;
    const Unit *cur = target;
    for (size_t qi = 0;; qi++) {
        for (size_t i = 0; i < count; i++) {
            Unit *u = &units[i];
            if (u == target || seen[i] || u->type != UNIT_SERVICE)
                continue;
            int hit = 0;
            for (int w = 0; w < 3 && !hit; w++) {
                const UnitStringList *list = w == 0 ? &u->requires : (w == 1 ? &u->part_of : &u->requisite);
                size_t cursor = 0;
                char name[UNIT_VALUE_LEN];
                while (dependency_next_name(list, &cursor, name, sizeof(name)))
                    if (name_matches(cur, name)) { hit = 1; break; }
            }
            if (hit) {
                seen[i] = 1;
                out[n++] = u;
            }
        }
        if (qi >= n)
            break;
        cur = out[qi];
    }

    free(seen);
    if (n == 0) {
        free(out);
        return NULL;
    }
    *n_out = n;
    return out;
}
