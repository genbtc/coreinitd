// sandbox.h — per-service sandboxing applied in the child before exec
#ifndef COREINITD_SANDBOX_H
#define COREINITD_SANDBOX_H

#include "unit_loader.h"

/* 1 if the unit asks for any mount/network namespace feature (they need root). */
int sandbox_wants_namespaces(const Unit *unit);

/* Mount and network namespace setup: PrivateTmp=, PrivateDevices=, PrivateNetwork=, ProtectSystem=,
 * ProtectHome=, ProtectKernelTunables=, ProtectControlGroups=, ReadWritePaths=, ReadOnlyPaths=,
 * InaccessiblePaths=. Runs in the forked child, after RootDirectory=, before privileges are dropped.
 * Returns 0 or -1 (errno set, reason printed). */
int sandbox_apply_namespaces(const Unit *unit);

/* CapabilityBoundingSet= and NoNewPrivileges=. Needs to run before setuid(). */
int sandbox_apply_privileges(const Unit *unit);

/* Capability name ("CAP_CHOWN") to number, -1 if unknown. */
int sandbox_capability_from_name(const char *name);

#endif
