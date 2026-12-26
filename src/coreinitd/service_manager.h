#ifndef COREINITD_SERVICE_MANAGER_H
#define COREINITD_SERVICE_MANAGER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "unit_loader.h"

typedef enum {
    SERVICE_INACTIVE,
    SERVICE_STARTING,
    SERVICE_ACTIVE,
    SERVICE_STOPPING,
    SERVICE_FAILED
} ServiceState;

/* Where a service is in its start/stop sequence while its state is STARTING or STOPPING. */
typedef enum {
    PHASE_NONE,
    PHASE_START_PRE,     /* ExecStartPre= running */
    PHASE_START_READY,   /* ExecStart= spawned, waiting for readiness (Type=exec/oneshot/forking/notify) */
    PHASE_START_POST,    /* ExecStartPost= running */
    PHASE_STOP_PRE,      /* ExecStop= running */
    PHASE_STOP_WAIT,     /* signals sent, waiting for the process to exit */
    PHASE_STOP_POST      /* ExecStopPost= running */
} ServicePhase;

struct ExecSeq;
struct sd_event_source;
struct sd_bus_slot;

typedef struct ServiceEntry {
    Unit *unit;
    pid_t pid;                /* main process, or -1 */
    pid_t pgid;               /* process group of the spawned process (what stop signals) */
    ServiceState state;
    ServicePhase phase;
    int last_status;
    int restart_count;        /* start attempts */
    int stopping;             /* a stop was requested (or a failed start is being torn down) */
    int mark_failed;          /* the unit is being torn down because a start step failed: end as FAILED */
    int pending_exit;         /* the main process exited while ExecStartPost= was still running */
    int pending_status;
    int start_failure;        /* the current teardown is the result of a failed start */
    int no_restart_once;      /* the failure just recorded must not trigger Restart= (failed Assert=) */
    char skip_reason[160];    /* why the last start was skipped (Condition*=, ExecCondition=) */
    uint64_t start_stamps[64];  /* CLOCK_MONOTONIC ms of recent starts, for StartLimitIntervalSec= */
    int stamp_count;
    char status_text[128];    /* STATUS= from sd_notify */
    int remain_exited;        /* active (exited): Type=oneshot with RemainAfterExit= */
    pid_t kill_pgid;          /* group the SIGKILL timer cleans up */

    struct ExecSeq *seq;              /* running Exec*= sequence of the current phase */
    struct ExecSeq *reload_seq;       /* running ExecReload= sequence */
    struct sd_event_source *start_timer;    /* TimeoutStartSec= */
    struct sd_event_source *kill_timer;     /* SIGKILL after TimeoutStopSec= */
    struct sd_event_source *restart_timer;  /* Restart= delay */
    struct sd_event_source *watchdog_timer; /* WatchdogSec= */
    uint64_t watchdog_usec;                 /* current limit (WATCHDOG_USEC= may change it), 0 = off */
    struct sd_bus_slot *bus_slot;           /* Type=dbus: NameOwnerChanged match */
    int watchdog_fired;                     /* the process is being killed for missing its watchdog */
    struct sd_event_source *pid_timer;      /* Type=forking: PIDFile= retry / liveness poll */
} ServiceEntry;

/* Events reported to the observer (the job engine) as units change state. */
typedef enum {
    SERVICE_EVENT_STARTED,        /* became active (ready) */
    SERVICE_EVENT_START_FAILED,   /* a start attempt failed or was cancelled */
    SERVICE_EVENT_STOPPED         /* a stop finished (also after an unexpected exit) */
} ServiceEvent;

typedef void (*ServiceObserver)(Unit *unit, ServiceEvent event, void *userdata);
/* Register an observer (up to 4; registering the same function twice keeps one). */
void service_manager_set_observer(ServiceObserver fn, void *userdata);
#define service_manager_add_observer service_manager_set_observer

/*
 * Socket activation hook: before a service is forked the manager asks which listening sockets
 * belong to it. Up to `max` descriptors (and their FileDescriptorName= names) are returned; the
 * child gets them as fds 3.. with LISTEN_PID/LISTEN_FDS/LISTEN_FDNAMES set.
 */
typedef int (*ServiceFdProvider)(const Unit *service, int *fds, const char **names, int max);
void service_manager_set_fd_provider(ServiceFdProvider fn);

/*
 * Start and stop are asynchronous state machines driven by the event loop; the job engine
 * (job.c) orders them. Results arrive as ServiceEvent notifications.
 *   service_manager_start:  0 = start begun (a STARTED or START_FAILED event follows),
 *                           1 = already active, 2 = already starting, -1 = refused or failed at once.
 *   service_manager_stop:   0 = stop begun (a STOPPED event follows), 1 = nothing to stop.
 *   service_manager_reload: runs ExecReload= without blocking; `done(unit, rc, userdata)` gets 0 or -1.
 *                           Returns 0 = started, 1 = not running, 2 = no ExecReload=, -1 = error.
 */
int service_manager_start(Unit *unit);
int service_manager_stop(Unit *unit);
typedef void (*ServiceReloadDone)(Unit *unit, int rc, void *userdata);
int service_manager_reload(Unit *unit, ServiceReloadDone done, void *userdata);

/* sd_notify support for Type=notify: path handed to services as $NOTIFY_SOCKET (NULL: unavailable),
 * and the receiver's hook with the kernel-verified sender PID and the message text. */
void service_manager_set_notify_path(const char *path);
void service_manager_notify(pid_t sender, uid_t sender_uid, const char *message);

int service_manager_release(Unit *unit);

void service_manager_reap(pid_t pid);
void service_manager_reap_status(pid_t pid, int status);
void service_manager_status(void);

/* One-line state ("active (running), PID 42, ..."); returns 1 if never started, 0 otherwise.
 * `active` (optional) is set to 1 when the service is active. */
int service_manager_state_text(const Unit *unit, char *buf, size_t len, int *active);

/* 1 if the unit has a service entry in an active, starting or stopping state. */
int service_manager_is_busy(const Unit *unit);
int service_manager_is_active(const Unit *unit);

/* Register the loaded unit table (names in Requires=/After=/... resolve against it). */
/* The unit registry: `loaded` units were read from files; the array has room for `capacity`
 * units in total, and slots [loaded, capacity) hold template instances created on demand.
 * Unused slots have an empty name. service_manager_units() returns the whole array. */
void service_manager_set_registry(Unit *units, size_t loaded, size_t capacity);
void service_manager_set_units(Unit *units, size_t count);

/* Called by StartLimitAction=exit (main installs event_loop_request_shutdown). */
void service_manager_set_exit_handler(void (*fn)(void));
Unit *service_manager_units(size_t *count);

/* Template instances (foo@bar.service from foo@.service). `name` may carry a directory and may
 * omit ".service". Returns the existing or newly created unit; NULL if the name is not an
 * instance name, there is no such template or the registry is full. */
Unit *service_manager_instantiate(const char *name);
/* Free an instance slot (-1 if it is still running or in use by a job). */
int service_manager_free_instance(Unit *unit);
/* Reclaim idle on-demand instances now (failed ones too if `failed_too`). */
void service_manager_gc_instances(int failed_too);
int service_manager_is_failed(const Unit *unit);

/* Emergency teardown without the event loop: cancel everything, SIGTERM, brief wait, SIGKILL. */
void service_manager_stop_all(void);

#endif
