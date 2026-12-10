#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dependency.h"

static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); failures++; } } while (0)

static void init(Unit *u, const char *name) {
    memset(u, 0, sizeof(*u));
    u->type = UNIT_SERVICE;
    snprintf(u->name, sizeof(u->name), "/etc/units/%s", name);
}
static void add(UnitStringList *l, const char *v) { snprintf(l->values[l->count++], UNIT_VALUE_LEN, "%s", v); }

static int pos(DependencyItem *p, size_t n, const Unit *u) {
    for (size_t i = 0; i < n; i++) if (p[i].unit == u) return (int)i;
    return -1;
}

int main(void) {
    Unit u[6];
    const char *names[] = {"a.service", "b.service", "c.service", "d.service", "e.service", "f.service"};
    for (int i = 0; i < 6; i++) init(&u[i], names[i]);

    /* name lookup: bare names mean .service, targets are ignored */
    CHECK(dependency_find(u, 6, "b") == &u[1], "bare name");
    CHECK(dependency_find(u, 6, "b.service") == &u[1], "full name");
    CHECK(dependency_find(u, 6, "nope") == NULL, "unknown");
    CHECK(dependency_find(u, 6, "x.target") == NULL, "target");
    CHECK(dependency_is_target("sockets.target") && !dependency_is_target("a.service"), "is_target");

    /* a After b c (space separated list); d Before a; roots in file order a..d */
    add(&u[0].after, "b.service c.service");
    add(&u[3].before, "a.service");
    Unit *roots[] = {&u[0], &u[1], &u[2], &u[3]};
    size_t n;
    DependencyItem *plan = dependency_start_plan(u, 6, roots, 4, &n);
    CHECK(plan != NULL, "plan");
    CHECK(n == 4, "plan size %zu", n);
    CHECK(pos(plan, n, &u[0]) == 3, "a last, got %d", pos(plan, n, &u[0]));
    CHECK(pos(plan, n, &u[1]) < pos(plan, n, &u[0]) && pos(plan, n, &u[2]) < pos(plan, n, &u[0]), "b,c before a");
    CHECK(pos(plan, n, &u[1]) == 0, "file order kept among independent units");

    /* Wants pulls in a unit that is not a root, Requires too, transitively; target ignored */
    add(&u[1].wants, "e");
    add(&u[1].requires, "sockets.target");
    add(&u[4].requires, "f.service");
    Unit *root_b[] = {&u[1]};
    free(plan);
    plan = dependency_start_plan(u, 6, root_b, 1, &n);
    CHECK(plan != NULL, "plan b");
    CHECK(n == 3, "closure size %zu", n);
    CHECK(pos(plan, n, &u[4]) >= 0 && pos(plan, n, &u[5]) >= 0, "e and f pulled in");
    for (size_t i = 0; i < n; i++) CHECK(!plan[i].broken, "nothing broken");

    /* Requires on a missing unit: broken, and so is whatever requires that unit */
    Unit v[3];
    init(&v[0], "x.service"); init(&v[1], "y.service"); init(&v[2], "z.service");
    add(&v[0].requires, "ghost.service");
    add(&v[1].requires, "x.service");
    add(&v[2].wants, "ghost2.service");
    Unit *vr[] = {&v[0], &v[1], &v[2]};
    free(plan);
    plan = dependency_start_plan(v, 3, vr, 3, &n);
    CHECK(plan != NULL, "plan v");
    CHECK(n == 3, "v plan");
    CHECK(plan[pos(plan, n, &v[0])].broken, "x broken");
    CHECK(plan[pos(plan, n, &v[1])].broken, "y broken (requires broken x)");
    CHECK(!plan[pos(plan, n, &v[2])].broken, "missing Wants= is not fatal");

    free(plan);

    /* Cycle: still returns every unit, reports the cycle */
    Unit c[2];
    init(&c[0], "p.service"); init(&c[1], "q.service");
    add(&c[0].after, "q"); add(&c[1].after, "p");
    Unit *cs[] = {&c[0], &c[1]}, *out[2];
    size_t lvl[3];  /* sized for the 3 unit sort below */
    CHECK(dependency_sort(cs, 2, out, lvl) == 1, "cycle detected");
    CHECK(out[0] && out[1] && out[0] != out[1], "cycle keeps all units");

    /* Levels: chain gives increasing depth, independents share 0 */
    Unit l[3];
    init(&l[0], "l0.service"); init(&l[1], "l1.service"); init(&l[2], "l2.service");
    add(&l[1].after, "l0"); add(&l[2].after, "l1");
    Unit *ls[] = {&l[2], &l[1], &l[0]}, *lo[3];
    CHECK(dependency_sort(ls, 3, lo, lvl) == 0, "no cycle");
    CHECK(lo[0] == &l[0] && lo[1] == &l[1] && lo[2] == &l[2], "chain order");
    CHECK(lvl[0] == 0 && lvl[1] == 1 && lvl[2] == 2, "levels %zu %zu %zu", lvl[0], lvl[1], lvl[2]);

    /* Dependents: Requires and PartOf, transitively */
    Unit d[4];
    init(&d[0], "base.service"); init(&d[1], "mid.service"); init(&d[2], "top.service"); init(&d[3], "other.service");
    add(&d[1].requires, "base"); add(&d[2].part_of, "mid.service");
    add(&d[3].after, "base");     /* ordering alone is not a dependency */
    size_t dn;
    Unit **dep = dependency_dependents(d, 4, &d[0], &dn);
    CHECK(dep && dn == 2, "dependents %zu", dn);
    CHECK(dep && dep[0] == &d[1] && dep[1] == &d[2], "dependents order");
    free(dep);
    dep = dependency_dependents(d, 4, &d[3], &dn);
    CHECK(dep == NULL && dn == 0, "no dependents");

    /* No ceiling: a 5000 unit chain (each After= the next name in file order reversed) orders correctly,
     * pulls in through Requires= from the last unit, and finds dependents all the way down. */
    enum { BIG = 5000 };
    Unit *big = calloc(BIG, sizeof(Unit));
    CHECK(big != NULL, "alloc big");
    if (big) {
        for (int i = 0; i < BIG; i++) {
            char nm[64];
            snprintf(nm, sizeof(nm), "u%04d.service", i);
            init(&big[i], nm);
            if (i > 0) {
                snprintf(nm, sizeof(nm), "u%04d", i - 1);
                add(&big[i].after, nm);
                add(&big[i].requires, nm);
            }
        }
        Unit *last = &big[BIG - 1];
        size_t bn;
        DependencyItem *bp = dependency_start_plan(big, BIG, &last, 1, &bn);
        CHECK(bp && bn == BIG, "pulled in the whole chain (%zu)", bn);
        for (size_t i = 0; bp && i < bn; i++)
            if (bp[i].unit != &big[i] || bp[i].broken) { CHECK(0, "chain order wrong at %zu", i); break; }
        free(bp);

        size_t bd;
        Unit **bdep = dependency_dependents(big, BIG, &big[0], &bd);
        CHECK(bdep && bd == BIG - 1, "dependents of the chain head (%zu)", bd);
        free(bdep);

        /* reversed file order: the sort must still produce the chain order */
        Unit **rev = calloc(BIG, sizeof(*rev)), **ord = calloc(BIG, sizeof(*ord));
        size_t *lv = calloc(BIG, sizeof(*lv));
        if (rev && ord && lv) {
            for (int i = 0; i < BIG; i++) rev[i] = &big[BIG - 1 - i];
            CHECK(dependency_sort(rev, BIG, ord, lv) == 0, "big sort");
            CHECK(ord[0] == &big[0] && ord[BIG - 1] == &big[BIG - 1] && lv[BIG - 1] == BIG - 1, "big sort order/levels");
        }
        free(rev); free(ord); free(lv);
        free(big);
    }

    if (failures) return 1;
    printf("dependency tests passed\n");
    return 0;
}
