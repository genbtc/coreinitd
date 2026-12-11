#ifndef COREINITD_SERVICE_MANAGER_H
#define COREINITD_SERVICE_MANAGER_H

#include <stddef.h>
#include <sys/types.h>
#include "unit_loader.h"

typedef enum {
    SERVICE_INACTIVE,
    SERVICE_STARTING,
    SERVICE_ACTIVE,
    SERVICE_STOPPING,
    SERVICE_FAILED
} ServiceState;

typedef struct {
    Unit *unit;
    pid_t pid;
    ServiceState state;
    int last_status;
    int restart_count;
    int stopping;
    int restart_after_stop;   /* set by `restart`: spawn again once the old process is reaped */
    int mark_failed;          /* the unit is being torn down because a start step failed: end as FAILED */
} ServiceEntry;

int service_manager_start(Unit *unit);
void service_manager_reap(pid_t pid);
void service_manager_reap_status(pid_t pid, int status);
void service_manager_status(void);

/*
 * Manual control (used by the control socket).
 *   service_manager_stop:    0 = SIGTERM sent (SIGKILL follows after TimeoutStopSec=) or a pending
 *                            restart was cancelled, 1 = the service was not running.
 *   service_manager_restart: 0 = restart scheduled / service started, -1 = could not start.
 *   service_manager_state_text: one-line state ("active (running), PID 42, ..."); returns 1 if the
 *                            service has never been started, 0 otherwise. `active` (optional) is set
 *                            to 1 when the service is running.
 */
int service_manager_stop(Unit *unit);
int service_manager_restart(Unit *unit);
/*
 * service_manager_reload: run the ExecReload= commands of a running service.
 *   0 = reloaded, 1 = not running, 2 = no ExecReload= configured, -1 = a command failed.
 */
int service_manager_reload(Unit *unit);
int service_manager_state_text(const Unit *unit, char *buf, size_t len, int *active);
void service_manager_stop_all(void);

/*
 * Dependency-aware entry points (After=/Before=/Requires=/Wants=/PartOf=).
 * service_manager_set_units() registers the loaded unit table used to resolve names.
 *   start_units:   start `roots` plus everything they pull in, in dependency order
 *                  (0 = every root started or already running, -1 = some failed).
 *   start_unit:    start_units() for one unit; returns -1 if that unit could not start.
 *   stop_unit:     stop the unit and everything that Requires=/is PartOf= it.
 *   restart_unit:  restart the unit and its currently running dependents.
 */
void service_manager_set_units(Unit *units, size_t count);
int service_manager_start_units(Unit *const *roots, size_t nroots);
int service_manager_start_unit(Unit *unit);
int service_manager_stop_unit(Unit *unit);
int service_manager_restart_unit(Unit *unit);

#endif
