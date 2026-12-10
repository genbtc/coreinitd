#ifndef COREINITD_DEPENDENCY_H
#define COREINITD_DEPENDENCY_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Dependency graph for [Unit] After=/Before=/Requires=/Wants=/PartOf=.
 *
 * Names in those verbs may be space separated lists and may omit the
 * suffix (bare names mean ".service"). Only the basename is compared.
 * Names ending in ".target" are ignored: coreinitd has no targets.
 *
 * Ordering only affects *spawn order* (Type=simple has no readiness
 * notification), but it is also used in reverse for shutdown.
 */

typedef struct {
    Unit *unit;
    int broken;          /* a Requires= dependency does not exist (directly or transitively) */
    char reason[160];    /* human readable explanation when broken */
} DependencyItem;

/* Find a unit by (possibly suffix-less) name; NULL if unknown or a ".target". */
Unit *dependency_find(Unit *units, size_t count, const char *name);

/* 1 when `name` refers to a target, which coreinitd treats as always satisfied. */
int dependency_is_target(const char *name);

/*
 * Build the ordered start plan for `roots`: the roots plus everything they pull in
 * through Requires=/Wants= (services only), sorted so that After=/Before= is honoured.
 * Ties keep the order of `units`. Cycles are reported on stderr and broken in file order.
 * Missing Requires= units mark the item (and everything requiring it) broken; missing
 * Wants= units only produce a warning. Returns the number of items written to `plan`.
 */
size_t dependency_start_plan(Unit *units, size_t count, Unit *const *roots, size_t nroots,
                             DependencyItem *plan, size_t plan_cap);

/*
 * Sort `set` (n units) into start order; `level[i]` receives the depth of out[i]
 * (0 = nothing in the set must start before it). Returns 1 if a cycle was found.
 */
int dependency_sort(Unit *const *set, size_t n, Unit **out, size_t *level);

/*
 * Units that must stop/restart together with `target`: everything that Requires= or is
 * PartOf= it, transitively (target itself excluded). Returns the count written to `out`.
 */
size_t dependency_dependents(Unit *units, size_t count, const Unit *target, Unit **out, size_t cap);

/* Iterate the individual names in a verb list (splits values on whitespace).
 * Pass *cursor = 0 initially; returns 0 when exhausted. */
int dependency_next_name(const UnitStringList *list, size_t *cursor, char *name, size_t name_len);

#endif
