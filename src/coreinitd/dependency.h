#ifndef COREINITD_DEPENDENCY_H
#define COREINITD_DEPENDENCY_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Dependency graph for [Unit] After=/Before=/Requires=/Wants=/PartOf=.
 *
 * Names in those verbs may be space separated lists and may omit the
 * suffix (bare names mean ".service"). Only the basename is compared.
 * Targets (.target units, loaded or built in) take part like any unit; a *.target name that no
 * loaded unit defines is ignored.
 *
 * Ordering only affects *spawn order* (Type=simple has no readiness
 * notification), but it is also used in reverse for shutdown.
 */

typedef struct {
    Unit *unit;
    int broken;          /* a Requires= dependency does not exist (directly or transitively) */
    char reason[160];    /* human readable explanation when broken */
} DependencyItem;

/* Find a unit by (possibly suffix-less) name; NULL if unknown. */
Unit *dependency_find(Unit *units, size_t count, const char *name);

/* Called by dependency_find for a name containing '@' that no unit has: may create the
 * instance from its template and return it (or NULL). */
typedef Unit *(*DependencyInstantiator)(const char *name);
void dependency_set_instantiator(DependencyInstantiator fn);

/* 1 when `name` ends in ".target". */
int dependency_is_target(const char *name);

/*
 * No fixed limits: like systemd, the graph is built from heap storage sized by the number of
 * units, so any number of units can be ordered. Functions that allocate return NULL (or -1)
 * after logging when memory runs out; callers must treat that as "cannot order" and fail closed.
 */

/*
 * Build the ordered start plan for `roots` (units inside `units[0..count)`): the roots plus
 * everything they pull in through Requires=/Wants= (services and targets), sorted so that
 * After=/Before= is honoured. Ties keep the order of `units`. Cycles are reported on stderr and
 * broken in file order. Missing Requires= units mark the item (and everything requiring it)
 * broken; missing Wants= units only produce a warning.
 * Returns a malloc'd array of *n_out items (free() it), or NULL with *n_out == 0 on failure or
 * when `roots` is empty.
 */
DependencyItem *dependency_start_plan(Unit *units, size_t count, Unit *const *roots, size_t nroots,
                                      size_t *n_out);

/*
 * Sort `set` (n units) into start order; `level[i]` (optional, n entries) receives the depth of
 * out[i] (0 = nothing in the set must start before it). `out` must hold n entries.
 * Returns 0, 1 if a cycle was found (all units are still emitted), or -1 on allocation failure.
 */
int dependency_sort(Unit *const *set, size_t n, Unit **out, size_t *level);

/*
 * Units that must stop/restart together with `target`: everything in `units` that Requires= or
 * is PartOf= it, transitively (target itself excluded), in discovery order. Returns a malloc'd
 * array of *n_out units (free() it); NULL with *n_out == 0 when there are none or on failure.
 */
Unit **dependency_dependents(Unit *units, size_t count, const Unit *target, size_t *n_out);

/* 1 if `first` must start before `second` (second After= first, or first Before= second). */
int dependency_orders_before(const Unit *first, const Unit *second);

/* 1 if `unit` Requires= or is PartOf= `target` (a direct dependency, not transitive). */
int dependency_depends_on(const Unit *unit, const Unit *target);

/* Iterate the individual names in a verb list (splits values on whitespace).
 * Pass *cursor = 0 initially; returns 0 when exhausted. */
int dependency_next_name(const UnitStringList *list, size_t *cursor, char *name, size_t name_len);

#endif
