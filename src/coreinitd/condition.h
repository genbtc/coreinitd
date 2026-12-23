#ifndef COREINITD_CONDITION_H
#define COREINITD_CONDITION_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Condition*= / Assert*= evaluation. The loader stores each setting as "Name=value" ("PathExists=/x"
 * for ConditionPathExists=/x). A value may start with `|` (trigger: it is enough that one trigger
 * holds) and/or `!` (negate). A list holds when every non-trigger entry holds and, if there are
 * triggers, at least one of them holds.
 *
 * Implemented: PathExists, PathExistsGlob, PathIsDirectory, PathIsSymbolicLink, PathIsMountPoint,
 * PathIsReadWrite, DirectoryNotEmpty, FileNotEmpty, FileIsExecutable, User, Group, Host,
 * Environment, KernelCommandLine, Architecture, CPUs, Memory, ACPower. Other names are logged and
 * assumed to hold (so a unit is not silently blocked by something coreinitd cannot check).
 *
 * Returns 1 if the list holds; otherwise 0 with `why` set to the first failing entry
 * ("ConditionPathExists=/x"). `kind` is "Condition" or "Assert" (only used for `why`).
 */
int condition_list_holds(const UnitStringList *list, const char *kind, char *why, size_t why_len);

/* Evaluate one "Name=value" entry (with its | and ! prefixes handled by the caller of the list
 * function; here `negate`/`trigger` are returned). Exposed for tests. */
int condition_check_one(const char *name, const char *value);

#endif
