#include <stdio.h>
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
    DependencyItem plan[8];
    size_t n = dependency_start_plan(u, 6, roots, 4, plan, 8);
    CHECK(n == 4, "plan size %zu", n);
    CHECK(pos(plan, n, &u[0]) == 3, "a last, got %d", pos(plan, n, &u[0]));
    CHECK(pos(plan, n, &u[1]) < pos(plan, n, &u[0]) && pos(plan, n, &u[2]) < pos(plan, n, &u[0]), "b,c before a");
    CHECK(pos(plan, n, &u[1]) == 0, "file order kept among independent units");

    /* Wants pulls in a unit that is not a root, Requires too, transitively; target ignored */
    add(&u[1].wants, "e");
    add(&u[1].requires, "sockets.target");
    add(&u[4].requires, "f.service");
    Unit *root_b[] = {&u[1]};
    n = dependency_start_plan(u, 6, root_b, 1, plan, 8);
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
    n = dependency_start_plan(v, 3, vr, 3, plan, 8);
    CHECK(n == 3, "v plan");
    CHECK(plan[pos(plan, n, &v[0])].broken, "x broken");
    CHECK(plan[pos(plan, n, &v[1])].broken, "y broken (requires broken x)");
    CHECK(!plan[pos(plan, n, &v[2])].broken, "missing Wants= is not fatal");

    /* Cycle: still returns every unit, reports the cycle */
    Unit c[2];
    init(&c[0], "p.service"); init(&c[1], "q.service");
    add(&c[0].after, "q"); add(&c[1].after, "p");
    Unit *cs[] = {&c[0], &c[1]}, *out[2];
    size_t lvl[2];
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
    Unit *dep[4];
    size_t dn = dependency_dependents(d, 4, &d[0], dep, 4);
    CHECK(dn == 2, "dependents %zu", dn);
    CHECK((dep[0] == &d[1] && dep[1] == &d[2]), "dependents order");

    if (failures) return 1;
    printf("dependency tests passed\n");
    return 0;
}
