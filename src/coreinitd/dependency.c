#include "dependency.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#define DEP_MAX 64   /* matches COREINITD_MAX_UNITS_CAPACITY */

static const char *base_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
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

Unit *dependency_find(Unit *units, size_t count, const char *name) {
    if (!name || !*name || dependency_is_target(name))
        return NULL;
    for (size_t i = 0; i < count; i++)
        if (name_matches(&units[i], name))
            return &units[i];
    return NULL;
}

int dependency_next_name(const UnitStringList *list, size_t *cursor, char *name, size_t name_len) {
    /* *cursor encodes value index * 4096 + offset within that value */
    size_t idx = *cursor / 4096, off = *cursor % 4096;
    while (idx < list->count) {
        const char *v = list->values[idx];
        size_t vl = strlen(v);
        while (off < vl && isspace((unsigned char)v[off])) off++;
        if (off >= vl) { idx++; off = 0; continue; }
        size_t start = off;
        while (off < vl && !isspace((unsigned char)v[off])) off++;
        size_t n = off - start;
        if (n >= name_len) n = name_len - 1;
        memcpy(name, v + start, n);
        name[n] = '\0';
        *cursor = idx * 4096 + off;
        return 1;
    }
    return 0;
}

static int index_of(Unit *const *set, size_t n, const Unit *u) {
    for (size_t i = 0; i < n; i++)
        if (set[i] == u) return (int)i;
    return -1;
}

/* Does list (of unit `owner`) name a member of `set`? Calls cb for each resolved index. */
static int list_member_indices(const UnitStringList *list, Unit *const *set, size_t n,
                               int *out, size_t cap) {
    size_t cursor = 0, found = 0;
    char name[UNIT_VALUE_LEN];
    while (dependency_next_name(list, &cursor, name, sizeof(name))) {
        if (dependency_is_target(name)) continue;
        for (size_t i = 0; i < n && found < cap; i++)
            if (name_matches(set[i], name)) { out[found++] = (int)i; break; }
    }
    return (int)found;
}

int dependency_sort(Unit *const *set, size_t n, Unit **out, size_t *level) {
    static unsigned char edge[DEP_MAX][DEP_MAX];   /* edge[a][b]: a must start before b */
    int hit[UNIT_LIST_MAX];
    int cycle = 0;
    size_t lvl[DEP_MAX] = {0};
    int done[DEP_MAX] = {0};

    if (n > DEP_MAX) {
        fprintf(stderr, "[dependency] %zu units exceed the supported %d; ordering only the first %d\n", n, DEP_MAX, DEP_MAX);
        n = DEP_MAX;
    }
    memset(edge, 0, sizeof(edge));

    for (size_t i = 0; i < n; i++) {
        int c = list_member_indices(&set[i]->after, set, n, hit, UNIT_LIST_MAX);
        for (int k = 0; k < c; k++)
            if ((size_t)hit[k] != i) edge[hit[k]][i] = 1;
        c = list_member_indices(&set[i]->before, set, n, hit, UNIT_LIST_MAX);
        for (int k = 0; k < c; k++)
            if ((size_t)hit[k] != i) edge[i][hit[k]] = 1;
    }

    size_t emitted = 0;
    while (emitted < n) {
        int pick = -1;
        for (size_t i = 0; i < n && pick < 0; i++) {
            if (done[i]) continue;
            int ready = 1;
            for (size_t j = 0; j < n; j++)
                if (!done[j] && edge[j][i]) { ready = 0; break; }
            if (ready) pick = (int)i;
        }
        if (pick < 0) {
            /* Cycle: take the first unfinished unit in file order and carry on. */
            cycle = 1;
            for (size_t i = 0; i < n; i++)
                if (!done[i]) { pick = (int)i; break; }
            fprintf(stderr, "[dependency] Ordering cycle involving %s; ignoring its After=/Before= constraints\n",
                    base_of(set[pick]->name));
        }
        size_t l = 0;
        for (size_t j = 0; j < n; j++)
            if (done[j] && edge[j][pick] && lvl[j] + 1 > l) l = lvl[j] + 1;
        lvl[pick] = l;
        done[pick] = 1;
        if (level) level[emitted] = l;
        out[emitted++] = set[pick];
    }
    return cycle;
}

static void add_unique(Unit **set, size_t *n, size_t cap, Unit *u) {
    for (size_t i = 0; i < *n; i++)
        if (set[i] == u) return;
    if (*n < cap) set[(*n)++] = u;
}

size_t dependency_start_plan(Unit *units, size_t count, Unit *const *roots, size_t nroots,
                             DependencyItem *plan, size_t plan_cap) {
    Unit *set[DEP_MAX];
    Unit *sorted[DEP_MAX];
    size_t n = 0;
    int broken[DEP_MAX] = {0};
    char reason[DEP_MAX][160];
    memset(reason, 0, sizeof(reason));

    for (size_t i = 0; i < nroots; i++)
        add_unique(set, &n, DEP_MAX, roots[i]);

    /* Pull in Requires=/Wants= closure (services only; sockets/timers set themselves up). */
    for (size_t i = 0; i < n; i++) {
        Unit *u = set[i];
        for (int strong = 1; strong >= 0; strong--) {
            const UnitStringList *list = strong ? &u->requires : &u->wants;
            size_t cursor = 0;
            char name[UNIT_VALUE_LEN];
            while (dependency_next_name(list, &cursor, name, sizeof(name))) {
                if (dependency_is_target(name)) continue;
                Unit *dep = dependency_find(units, count, name);
                if (!dep) {
                    fprintf(stderr, "[dependency] %s=%s of %s: no such unit%s\n",
                            strong ? "Requires" : "Wants", name, base_of(u->name),
                            strong ? " (unit will not start)" : " (ignored)");
                    if (strong) {
                        broken[i] = 1;
                        snprintf(reason[i], sizeof(reason[i]), "Requires=%.100s: no such unit", name);
                    }
                    continue;
                }
                if (dep == u) continue;
                if (dep->type == UNIT_SERVICE)
                    add_unique(set, &n, DEP_MAX, dep);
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
                int di = dep ? index_of(set, n, dep) : -1;
                if (di >= 0 && broken[di]) {
                    broken[i] = changed = 1;
                    snprintf(reason[i], sizeof(reason[i]), "Requires=%.100s which cannot start", name);
                    break;
                }
            }
        }
    }

    size_t level[DEP_MAX];
    dependency_sort(set, n, sorted, level);

    size_t out = 0;
    for (size_t i = 0; i < n && out < plan_cap; i++) {
        int si = index_of(set, n, sorted[i]);
        plan[out].unit = sorted[i];
        plan[out].broken = broken[si];
        snprintf(plan[out].reason, sizeof(plan[out].reason), "%s", reason[si]);
        out++;
    }
    return out;
}

size_t dependency_dependents(Unit *units, size_t count, const Unit *target, Unit **out, size_t cap) {
    size_t n = 0;
    Unit *queue[DEP_MAX];
    size_t qn = 0, qi = 0;
    queue[qn++] = (Unit *)target;

    while (qi < qn) {
        const Unit *cur = queue[qi++];
        for (size_t i = 0; i < count; i++) {
            Unit *u = &units[i];
            if (u == target || u->type != UNIT_SERVICE) continue;
            int hit = 0;
            for (int w = 0; w < 2 && !hit; w++) {
                const UnitStringList *list = w ? &u->part_of : &u->requires;
                size_t cursor = 0;
                char name[UNIT_VALUE_LEN];
                while (dependency_next_name(list, &cursor, name, sizeof(name)))
                    if (name_matches(cur, name)) { hit = 1; break; }
            }
            if (!hit) continue;
            int seen = 0;
            for (size_t k = 0; k < n; k++) if (out[k] == u) seen = 1;
            if (seen) continue;
            if (n < cap) out[n++] = u;
            if (qn < DEP_MAX) queue[qn++] = u;
        }
    }
    return n;
}
