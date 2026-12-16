#ifndef COREINITD_JOB_H
#define COREINITD_JOB_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Job engine: asynchronous start/stop/restart transactions over the service state machine.
 *
 * A start job pulls in the unit's Requires=/Wants= closure (dependency_start_plan) and starts
 * each unit only once everything ordered before it (After=/Before=) has finished starting, i.e.
 * is active (Type= readiness) or has failed. Independent units start in parallel. A failed
 * Requires= dependency fails its dependents. A stop job stops the unit's dependents first and
 * waits for them to exit before signalling the unit they depend on.
 *
 * Nothing blocks: jobs advance from service state events. `done` (optional) is called exactly
 * once with ok = 1 if the requested unit(s) ended up as asked; it may be called before the
 * job_* function returns.
 */
typedef void (*JobDone)(int ok, void *userdata);

/* Start `roots` (and what they pull in). Returns 0 if the job was created, -1 on error
 * (then `done` is not called). */
int job_start(Unit *const *roots, size_t nroots, JobDone done, void *userdata);

/* Stop `unit` after the running units that depend on it. */
int job_stop(Unit *unit, JobDone done, void *userdata);

/* Stop `unit` and its running dependents, then start them again. */
int job_restart(Unit *unit, JobDone done, void *userdata);

/* Stop every service in dependency order (used at shutdown). Always calls `done` eventually. */
int job_stop_all(JobDone done, void *userdata);

/* Is `unit` part of a job in flight? */
int job_unit_in_use(const Unit *unit);

/* Number of jobs in flight. */
int job_count(void);

#endif
