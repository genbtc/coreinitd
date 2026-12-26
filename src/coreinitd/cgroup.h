#ifndef COREINITD_CGROUP_H
#define COREINITD_CGROUP_H
/*
 * cgroup v2 process tracking and resource limits. Used when a unified cgroup hierarchy is mounted
 * (or COREINITD_CGROUP_ROOT points at one, which is how the tests run); otherwise every function is
 * a harmless no-op and coreinitd falls back to process groups.
 */
#include <sys/types.h>
#include "unit_loader.h"

int cgroup_available(void);
/* Path of the unit's cgroup into buf; 0 when cgroups are unavailable. */
int cgroup_unit_path(const Unit *unit, char *buf, size_t len);
/* Parent, before fork(): create the cgroup and write MemoryMax=/CPUQuota=/... Failures only warn. */
void cgroup_prepare(const Unit *unit);
/* Child, after fork(): move the calling process into the cgroup. */
void cgroup_enter(const Unit *unit);
/* Signal every process in the cgroup. Returns the number signalled. */
int cgroup_kill(const Unit *unit, int sig);
/* Number of processes still in the cgroup. */
int cgroup_count(const Unit *unit);
/* Remove the (empty) cgroup. */
void cgroup_release(const Unit *unit);
/* Does the unit set any cgroup resource limit? */
int cgroup_unit_has_limits(const Unit *unit);

#endif
