#ifndef COREINITD_SPAWN_ENV_H
#define COREINITD_SPAWN_ENV_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Expand systemd-style specifiers in `in` into `out`.
 *
 * Supported: %% (literal %), %h (home directory), %t (runtime directory:
 * $XDG_RUNTIME_DIR, else /run/user/UID, or /run for root), %n (unit file
 * name), %p (unit name without its type suffix), %u (user name), %U (UID).
 * Unknown specifiers and a trailing lone '%' are copied through unchanged.
 *
 * `unit_name` may be a path; only its last component is used.
 * Returns 0 on success, -1 if the result does not fit in `out_len` bytes or a
 * supported specifier cannot be resolved.
 */
int expand_specifiers(const char *in, char *out, size_t out_len, const char *unit_name);

/*
 * Apply the unit's Environment= entries to the current process with setenv().
 * Meant to be called in the forked child just before exec. Each entry may hold
 * several space-separated assignments; "double" or 'single' quotes group
 * values that contain spaces. Specifiers in values are expanded.
 *
 * Invalid assignments are reported on stderr and skipped; the rest are still
 * applied. Returns 0 if every assignment was applied, -1 otherwise.
 */
int apply_unit_environment(const Unit *unit);

#endif
