#define _GNU_SOURCE
#include "service_manager.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <systemd/sd-bus.h>
#include <inttypes.h>
#include "calendar.h"
#include <time.h>
#include <dirent.h>
#include <fcntl.h>
#include <systemd/sd-event.h>
#include "config.h"
#include "event_loop.h"
#include "spawn_env.h"
#include "exec_hooks.h"
#include "exec_seq.h"
#include "dependency.h"
#include "job.h"
#include "condition.h"
#include "logging.h"
#include "cgroup.h"

int parse_sec_to_int(const char *str, int *out);

static ServiceEntry service_table[COREINITD_MAX_SERVICES_CAPACITY];
static size_t service_count = 0;


static const char *service_state_name(ServiceState state) {
    switch (state) {
        case SERVICE_INACTIVE: return "inactive";
        case SERVICE_STARTING: return "starting";
        case SERVICE_ACTIVE: return "active";
        case SERVICE_STOPPING: return "stopping";
        case SERVICE_FAILED: return "failed";
    }
    return "unknown";
}

static int bounded_strlen(const char *value, size_t capacity, size_t *len) {
    if (!value || capacity == 0)
        return -1;

    const void *terminator = memchr(value, '\0', capacity);
    if (!terminator)
        return -1;

    if (len)
        *len = (const char *)terminator - value;
    return 0;
}

static const char *unit_name_or_unknown(const Unit *unit) {
    if (!unit)
        return "<null-unit>";
    if (bounded_strlen(unit->name, sizeof(unit->name), NULL) != 0)
        return "<unterminated-unit-name>";
    if (unit->name[0] == '\0')
        return "<unnamed-unit>";
    return unit->name;
}

static int unit_field_is_nonempty(const char *field, size_t capacity, const char *field_name, const Unit *unit) {
    size_t len = 0;
    if (bounded_strlen(field, capacity, &len) != 0) {
        fprintf(stderr, "[service_manager] %s for %s is not safely NUL-terminated within %zu bytes\n",
                field_name, unit_name_or_unknown(unit), capacity);
        return 0;
    }

    return len > 0;
}

static int parse_seconds_or_default(const char *value, size_t capacity, int fallback) {
    int seconds;
    size_t len = 0;

    if (bounded_strlen(value, capacity, &len) != 0 || len == 0)
        return fallback;
    if (parse_sec_to_int(value, &seconds) == 0)
        return seconds;
    fprintf(stderr, "[service_manager] Invalid time value '%s', using %ds\n", value, fallback);
    return fallback;
}

#define DEFAULT_START_TIMEOUT_SEC 90

static int start_timeout_sec(const Unit *unit) {
    return parse_seconds_or_default(unit->timeout_start_sec, sizeof(unit->timeout_start_sec),
                                    DEFAULT_START_TIMEOUT_SEC);
}

static int stop_timeout_sec(const Unit *unit) {
    return parse_seconds_or_default(unit->timeout_stop_sec, sizeof(unit->timeout_stop_sec), 5);
}

/* ExecStart= with a '-' prefix: any exit status counts as success. */
static int exec_start_ignores_failure(const Unit *unit) {
    ExecPrefix prefix;
    exec_parse_prefix(unit->exec_start, &prefix);
    return prefix.ignore_failure;
}

static int signal_by_name(const char *tok) {
    static const struct { const char *name; int sig; } table[] = {
        {"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT}, {"ILL", SIGILL}, {"TRAP", SIGTRAP}, {"ABRT", SIGABRT},
        {"BUS", SIGBUS}, {"FPE", SIGFPE}, {"KILL", SIGKILL}, {"USR1", SIGUSR1}, {"SEGV", SIGSEGV}, {"USR2", SIGUSR2},
        {"PIPE", SIGPIPE}, {"ALRM", SIGALRM}, {"TERM", SIGTERM}, {"CHLD", SIGCHLD}, {"CONT", SIGCONT},
        {"STOP", SIGSTOP}, {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN}, {"TTOU", SIGTTOU},
    };
    if (strncasecmp(tok, "SIG", 3) == 0)
        tok += 3;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcasecmp(tok, table[i].name) == 0)
            return table[i].sig;
    return 0;
}

/* Does `status` (a wait status) match an exit-status list? Entries are exit codes (`3`), ranges
 * (`1-5`) and signal names (`SIGTERM`, `TERM`). A bare number also matches a terminating signal of
 * that number (older coreinitd behaviour). */
static int status_in_list(const UnitStringList *list, int status) {
    if (!list || (!WIFEXITED(status) && !WIFSIGNALED(status)))
        return 0;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status);

    for (size_t i = 0; i < list->count && i < UNIT_LIST_MAX; i++) {
        char buf[UNIT_VALUE_LEN];
        snprintf(buf, sizeof(buf), "%s", list->values[i]);
        char *save = NULL;
        for (char *tok = strtok_r(buf, " \t,", &save); tok; tok = strtok_r(NULL, " \t,", &save)) {
            char *end;
            long lo = strtol(tok, &end, 10);
            if (end != tok && *end == '\0') {
                if (lo == code)
                    return 1;
            } else if (end != tok && *end == '-') {
                long hi = strtol(end + 1, &end, 10);
                if (*end == '\0' && code >= lo && code <= hi)
                    return 1;
            } else if (WIFSIGNALED(status) && signal_by_name(tok) == WTERMSIG(status)) {
                return 1;
            }
        }
    }
    return 0;
}

static int status_is_success(const Unit *unit, int status) {
    if (!unit)
        return 0;

    if (exec_start_ignores_failure(unit))
        return 1;

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 1;
    return status_in_list(&unit->success_exit_status, status);
}

static int status_forces_restart(const Unit *unit, int status) {
    if (!unit)
        return 0;

    return status_in_list(&unit->restart_force_exit_status, status);
}

#define SYNTHETIC_FAILURE (1 << 8)      /* wait status "exit 1" for failures without a process */

static int restart_policy_allows(const Unit *unit, int status, int watchdog) {
    if (!unit)
        return 0;

    size_t restart_len = 0;
    if (bounded_strlen(unit->restart, sizeof(unit->restart), &restart_len) != 0) {
        fprintf(stderr, "[service_manager] Restart policy for %s is not safely NUL-terminated; not restarting\n",
                unit_name_or_unknown(unit));
        return 0;
    }

    const char *policy = restart_len > 0 ? unit->restart : "no";

    if (status_in_list(&unit->restart_prevent_exit_status, status))
        return 0;                         /* RestartPreventExitStatus= beats everything below */
    if (status_forces_restart(unit, status))
        return 1;

    if (strcasecmp(policy, "no") == 0 || strcasecmp(policy, "false") == 0)
        return 0;
    if (strcasecmp(policy, "always") == 0)
        return 1;
    if (strcasecmp(policy, "on-failure") == 0)
        return !status_is_success(unit, status);
    if (strcasecmp(policy, "on-success") == 0)
        return status_is_success(unit, status) && !watchdog;
    if (strcasecmp(policy, "on-watchdog") == 0)
        return watchdog;
    if (strcasecmp(policy, "on-abnormal") == 0)
        return watchdog || WIFSIGNALED(status) || status == SYNTHETIC_FAILURE;
    if (strcasecmp(policy, "on-abort") == 0)
        return WIFSIGNALED(status) && !status_is_success(unit, status);

    fprintf(stderr, "[service_manager] Unsupported Restart=%s for %s; not restarting\n",
            policy, unit_name_or_unknown(unit));
    return 0;
}

static void (*exit_handler)(void) = NULL;

void service_manager_set_exit_handler(void (*fn)(void)) {
    exit_handler = fn;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/*
 * StartLimitBurst= starts are allowed within StartLimitIntervalSec= (default 10s once a burst is
 * set; 0 disables the limit). Without StartLimitBurst= there is no limit. The start is recorded
 * when allowed. StartLimitAction=exit shuts coreinitd down when the limit is hit.
 */
static int start_limit_allows(ServiceEntry *entry) {
    if (!entry || !entry->unit) {
        fprintf(stderr, "[service_manager] Cannot evaluate start limit for a NULL service entry\n");
        return 0;
    }

    int burst = entry->unit->start_limit_burst;
    if (burst <= 0)
        return 1;
    if (burst > 64)
        burst = 64;

    int interval = parse_seconds_or_default(entry->unit->start_limit_interval_sec,
                                            sizeof(entry->unit->start_limit_interval_sec), 10);
    if (interval <= 0 && entry->unit->start_limit_interval_sec[0] == '0')
        return 1;                                 /* StartLimitIntervalSec=0: no limit */

    uint64_t now = monotonic_ms();
    uint64_t window = (uint64_t)interval * 1000;
    int recent = 0, kept = 0;
    for (int i = 0; i < entry->stamp_count; i++) {
        if (now - entry->start_stamps[i] <= window) {
            entry->start_stamps[kept++] = entry->start_stamps[i];
            recent++;
        }
    }
    entry->stamp_count = kept;

    if (recent >= burst) {
        fprintf(stderr, "[service_manager] Start limit hit for %s (StartLimitBurst=%d within %ds)\n",
                unit_name_or_unknown(entry->unit), burst, interval);
        const char *action = entry->unit->start_limit_action;
        if (action[0] && strcasecmp(action, "none") != 0) {
            if (strcasecmp(action, "exit") == 0 || strcasecmp(action, "exit-force") == 0) {
                fprintf(stderr, "[service_manager] StartLimitAction=%s: shutting coreinitd down\n", action);
                if (exit_handler)
                    exit_handler();
            } else {
                fprintf(stderr, "[service_manager] StartLimitAction=%s is not supported (coreinitd is not PID 1); ignoring\n",
                        action);
            }
        }
        return 0;
    }

    if (entry->stamp_count < 64)
        entry->start_stamps[entry->stamp_count++] = now;
    return 1;
}

/*
 * Signal a service. Each service runs in its own process group (see spawn_service), so by default
 * the whole group is signalled: the `sh -c` wrapper and everything it started die together
 * instead of being left behind. KillMode=process restricts the signal to the main PID.
 */
static void signal_entry(const ServiceEntry *entry, int sig) {
    pid_t pid = entry->pid;
    if (pid <= 0)
        return;
    if (strcasecmp(entry->unit->kill_mode, "process") == 0) {
        kill(pid, sig);
        return;
    }
    pid_t pg = entry->pgid > 0 ? entry->pgid : pid;
    if (kill(-pg, sig) < 0 && errno == ESRCH)
        kill(pid, sig);
    cgroup_kill(entry->unit, sig);       /* anything that left the process group is still in the cgroup */
}

/* ---- observer ---------------------------------------------------------- */

#define MAX_OBSERVERS 4
static struct { ServiceObserver fn; void *ud; } observers[MAX_OBSERVERS];
static size_t observer_count = 0;

void service_manager_set_observer(ServiceObserver fn, void *userdata) {
    for (size_t i = 0; i < observer_count; i++)
        if (observers[i].fn == fn) {
            observers[i].ud = userdata;
            return;
        }
    if (fn && observer_count < MAX_OBSERVERS) {
        observers[observer_count].fn = fn;
        observers[observer_count].ud = userdata;
        observer_count++;
    } else if (fn) {
        fprintf(stderr, "[service_manager] Too many observers\n");
    }
}

static ServiceFdProvider fd_provider = NULL;

void service_manager_set_fd_provider(ServiceFdProvider fn) {
    fd_provider = fn;
}

static void schedule_gc(void);

static void emit(ServiceEntry *entry, ServiceEvent ev) {
    if (!entry || !entry->unit)
        return;
    for (size_t i = 0; i < observer_count; i++)
        observers[i].fn(entry->unit, ev, observers[i].ud);
    if (entry->unit->instance == 1 && ev != SERVICE_EVENT_STARTED)
        schedule_gc();               /* idle on-demand instances are forgotten, like systemd's GC */
}

/* ---- types -------------------------------------------------------------- */

typedef enum { TYPE_SIMPLE, TYPE_EXEC, TYPE_ONESHOT, TYPE_FORKING, TYPE_NOTIFY, TYPE_DBUS } ServiceKind;

static const char *notify_path = NULL;

void service_manager_set_notify_path(const char *path) {
    notify_path = path;
}

static ServiceKind service_kind(const Unit *unit) {
    const char *t = unit->type_name;
    if (!t[0] || strcasecmp(t, "simple") == 0 || strcasecmp(t, "idle") == 0)
        return TYPE_SIMPLE;
    if (strcasecmp(t, "exec") == 0)
        return TYPE_EXEC;
    if (strcasecmp(t, "oneshot") == 0)
        return TYPE_ONESHOT;
    if (strcasecmp(t, "forking") == 0)
        return TYPE_FORKING;
    if (strcasecmp(t, "notify") == 0) {
        if (notify_path)
            return TYPE_NOTIFY;
        fprintf(stderr, "[service_manager] %s: no notification socket available, treating Type=notify as Type=simple\n",
                unit_name_or_unknown(unit));
        return TYPE_SIMPLE;
    }
    if (strcasecmp(t, "dbus") == 0) {
        if (unit->bus_name[0])
            return TYPE_DBUS;
        fprintf(stderr, "[service_manager] %s: Type=dbus needs BusName=; treating it as Type=simple\n",
                unit_name_or_unknown(unit));
        return TYPE_SIMPLE;
    }
    else
        fprintf(stderr, "[service_manager] %s: unknown Type=%s, treating it as Type=simple\n",
                unit_name_or_unknown(unit), t);
    return TYPE_SIMPLE;
}

/* ---- helpers ------------------------------------------------------------ */


static ServiceEntry *find_entry(Unit *unit) {
    if (!unit)
        return NULL;
    for (size_t i = 0; i < service_count; i++)
        if (service_table[i].unit == unit)
            return &service_table[i];
    return NULL;
}

static void cancel_source(sd_event_source **src) {
    if (*src) {
        sd_event_source_set_enabled(*src, SD_EVENT_OFF);
        sd_event_source_unref(*src);
        *src = NULL;
    }
}

static void cancel_seq(ServiceEntry *entry) {
    cancel_source(&entry->pid_timer);     /* PIDFile= retry / liveness poll */
    if (entry->seq) {
        ExecSeq *s = entry->seq;
        entry->seq = NULL;
        exec_seq_cancel(s);
    }
}

static int arm_timer(ServiceEntry *entry, sd_event_source **slot, int seconds,
                     sd_event_time_handler_t handler) {
    cancel_source(slot);
    if (!event || seconds <= 0)
        return 0;
    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return sd_event_add_time(event, slot, CLOCK_MONOTONIC, now + (uint64_t)seconds * 1000000, 0,
                             handler, entry) < 0 ? -1 : 0;
}

static void begin_stop_post(ServiceEntry *entry);
static void finalize(ServiceEntry *entry);
static void start_failed(ServiceEntry *entry, int status, const char *why);
static int dbus_wait_for_name(ServiceEntry *entry);
static void start_post(ServiceEntry *entry);

/* ---- Restart= ------------------------------------------------------------ */

static int begin_start(ServiceEntry *entry);

static int on_restart_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    ServiceEntry *entry = userdata;
    sd_event_source_unref(s);
    entry->restart_timer = NULL;

    if (entry->stopping || entry->pid > 0 || entry->phase != PHASE_NONE)
        return 0;
    fprintf(stderr, "[service_manager] Restarting %s\n", unit_name_or_unknown(entry->unit));
    begin_start(entry);
    return 0;
}

static void schedule_restart(ServiceEntry *entry) {
    int delay = parse_seconds_or_default(entry->unit->restart_sec, sizeof(entry->unit->restart_sec), 1);
    if (!event) {
        fprintf(stderr, "[service_manager] No event loop available; cannot restart %s\n",
                unit_name_or_unknown(entry->unit));
        return;
    }

    cancel_source(&entry->restart_timer);
    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0 ||
        sd_event_add_time(event, &entry->restart_timer, CLOCK_MONOTONIC,
                          now + (uint64_t)delay * 1000000, 0, on_restart_timer, entry) < 0) {
        fprintf(stderr, "[service_manager] Failed to schedule restart for %s\n", unit_name_or_unknown(entry->unit));
        entry->restart_timer = NULL;
        return;
    }

    entry->state = SERVICE_STARTING;
    fprintf(stderr, "[service_manager] Scheduled restart for %s in %ds\n", unit_name_or_unknown(entry->unit), delay);
}

/* ---- kill escalation ------------------------------------------------------ */

static int on_kill_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    ServiceEntry *entry = userdata;
    sd_event_source_unref(s);
    entry->kill_timer = NULL;

    pid_t pgid = entry->kill_pgid;
    if (pgid <= 0)
        return 0;
    if (strcasecmp(entry->unit->kill_mode, "process") != 0 && cgroup_count(entry->unit) > 0) {
        fprintf(stderr, "[service_manager] %s: cgroup still has processes, sending SIGKILL\n", unit_name_or_unknown(entry->unit));
        cgroup_kill(entry->unit, SIGKILL);
    }
    if (strcasecmp(entry->unit->send_sigkill, "no") == 0 || strcasecmp(entry->unit->send_sigkill, "false") == 0 ||
        strcmp(entry->unit->send_sigkill, "0") == 0) {
        fprintf(stderr, "[service_manager] %s did not exit after SIGTERM; SendSIGKILL=no, leaving it\n",
                unit_name_or_unknown(entry->unit));
        return 0;
    }
    int process_only = strcasecmp(entry->unit->kill_mode, "process") == 0;

    if (process_only) {
        if (entry->pid > 0) {
            fprintf(stderr, "[service_manager] %s did not exit after SIGTERM, sending SIGKILL (PID %d)\n",
                    unit_name_or_unknown(entry->unit), pgid);
            kill(entry->pid, SIGKILL);
        }
    } else if (kill(-pgid, 0) == 0) {
        fprintf(stderr, "[service_manager] %s still has processes after SIGTERM, sending SIGKILL to group %d\n",
                unit_name_or_unknown(entry->unit), pgid);
        kill(-pgid, SIGKILL);
    }
    return 0;
}

/* ---- starting -------------------------------------------------------------- */

static int on_start_timeout(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    ServiceEntry *entry = userdata;
    sd_event_source_unref(s);
    entry->start_timer = NULL;
    start_failed(entry, SYNTHETIC_FAILURE, "start timed out");
    return 0;
}

/* ---- Type=dbus ------------------------------------------------------------------- */

static sd_bus *bus_conn = NULL;

static int dbus_connect(void) {
    if (bus_conn)
        return 0;
    sd_bus *b = NULL;
    int r = geteuid() == 0 ? sd_bus_open_system(&b) : sd_bus_open_user(&b);
    if (r < 0) {
        fprintf(stderr, "[service_manager] Cannot connect to the D-Bus %s bus: %s\n",
                geteuid() == 0 ? "system" : "session", strerror(-r));
        return -1;
    }
    if (event)
        sd_bus_attach_event(b, event, SD_EVENT_PRIORITY_NORMAL);
    bus_conn = b;
    return 0;
}

static void dbus_name_seen(ServiceEntry *entry) {
    if (entry->bus_slot) {
        sd_bus_slot_unref(entry->bus_slot);
        entry->bus_slot = NULL;
    }
    if (entry->phase == PHASE_START_READY && entry->pid > 0) {
        fprintf(stderr, "[service_manager] %s acquired %s\n", unit_name_or_unknown(entry->unit), entry->unit->bus_name);
        start_post(entry);
    }
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    ServiceEntry *entry = userdata;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) >= 0 && new_owner && *new_owner)
        dbus_name_seen(entry);
    return 0;
}

static int dbus_wait_for_name(ServiceEntry *entry) {
    if (dbus_connect() < 0)
        return -1;
    if (entry->bus_slot) {
        sd_bus_slot_unref(entry->bus_slot);
        entry->bus_slot = NULL;
    }
    char match[320];
    snprintf(match, sizeof(match),
             "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
             "member='NameOwnerChanged',arg0='%s'", entry->unit->bus_name);
    if (sd_bus_add_match(bus_conn, &entry->bus_slot, match, on_name_owner_changed, entry) < 0)
        return -1;
    /* it may already be there (a restart, or a very quick service) */
    sd_bus_creds *creds = NULL;
    if (sd_bus_get_name_creds(bus_conn, entry->unit->bus_name, 0, &creds) >= 0) {
        sd_bus_creds_unref(creds);
        dbus_name_seen(entry);
    }
    return 0;
}

/* ---- WatchdogSec= ---------------------------------------------------------------- */

static uint64_t watchdog_limit_usec(const Unit *unit) {
    uint64_t v = 0;
    if (!unit->watchdog_sec[0] || parse_timespan_usec(unit->watchdog_sec, &v) < 0 || v == UINT64_MAX)
        return 0;
    return v;
}

static int on_watchdog_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    ServiceEntry *entry = userdata;
    sd_event_source_unref(s);
    entry->watchdog_timer = NULL;
    if (entry->state != SERVICE_ACTIVE || entry->pid <= 0)
        return 0;
    fprintf(stderr, "[service_manager] Watchdog timeout (limit %" PRIu64 "us) for %s; sending SIGABRT\n",
            entry->watchdog_usec, unit_name_or_unknown(entry->unit));
    entry->watchdog_fired = 1;
    kill(entry->pid, SIGABRT);
    entry->kill_pgid = entry->pgid;
    cancel_source(&entry->kill_timer);
    uint64_t now;
    if (event && sd_event_now(event, CLOCK_MONOTONIC, &now) >= 0 &&
        sd_event_add_time(event, &entry->kill_timer, CLOCK_MONOTONIC,
                          now + (uint64_t)stop_timeout_sec(entry->unit) * 1000000, 0, on_kill_timer, entry) < 0)
        entry->kill_timer = NULL;
    return 0;
}

static void watchdog_arm(ServiceEntry *entry) {
    cancel_source(&entry->watchdog_timer);
    if (!event || entry->watchdog_usec == 0)
        return;
    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0 ||
        sd_event_add_time(event, &entry->watchdog_timer, CLOCK_MONOTONIC, now + entry->watchdog_usec, 1000,
                          on_watchdog_timer, entry) < 0)
        entry->watchdog_timer = NULL;
}

static void start_complete(ServiceEntry *entry) {
    entry->watchdog_usec = watchdog_limit_usec(entry->unit);
    entry->watchdog_fired = 0;
    cancel_source(&entry->start_timer);
    entry->phase = PHASE_NONE;
    entry->state = SERVICE_ACTIVE;
    watchdog_arm(entry);
    emit(entry, SERVICE_EVENT_STARTED);
}

static void handle_exit(ServiceEntry *entry, int status);

static void post_done(void *ud, int failures) {
    ServiceEntry *entry = ud;
    entry->seq = NULL;

    if (failures > 0) {
        /* Like systemd: a failed ExecStartPost= takes the service down and fails the unit. */
        start_failed(entry, SYNTHETIC_FAILURE, "ExecStartPost failed");
        return;
    }

    if (entry->pending_exit) {
        int status = entry->pending_status;
        entry->pending_exit = 0;
        if (!status_is_success(entry->unit, status)) {
            start_failed(entry, status, "process failed during start");
            return;
        }
        cancel_source(&entry->start_timer);
        if (service_kind(entry->unit) == TYPE_ONESHOT && entry->unit->remain_after_exit) {
            entry->phase = PHASE_NONE;
            entry->state = SERVICE_ACTIVE;
            entry->remain_exited = 1;
            emit(entry, SERVICE_EVENT_STARTED);
            return;
        }
        entry->phase = PHASE_NONE;
        entry->state = SERVICE_ACTIVE;
        emit(entry, SERVICE_EVENT_STARTED);
        handle_exit(entry, status);
        return;
    }

    start_complete(entry);
}

/* The main process is ready (or, for Type=oneshot, finished): run ExecStartPost=. */
static void start_post(ServiceEntry *entry) {
    entry->phase = PHASE_START_POST;
    int post_timeout = entry->unit->timeout_start_sec[0] ? start_timeout_sec(entry->unit) : EXEC_POST_TIMEOUT_SEC;
    ExecContext ctx = { .main_pid = entry->pid };
    ExecSeq *s = NULL;
    if (exec_seq_start(entry->unit, &entry->unit->exec_start_post, "ExecStartPost", post_timeout, 1, &ctx,
                       post_done, entry, &s) < 0) {
        start_failed(entry, SYNTHETIC_FAILURE, "cannot run ExecStartPost");
        return;
    }
    if (s)
        entry->seq = s;
}

/* Fork ExecStart=. Returns 0 and sets entry->pid; for Type=exec waits for the exec to succeed. */
static int spawn_main(ServiceEntry *entry, ServiceKind kind) {
    Unit *unit = entry->unit;
    ExecPrefix prefix;
    const char *exec_text = exec_parse_prefix(unit->exec_start, &prefix);
    if (!*exec_text) {
        fprintf(stderr, "[service_manager] ExecStart of %s has no command\n", unit_name_or_unknown(unit));
        return -1;
    }

    char command[UNIT_VALUE_LEN * 4];
    if (expand_specifiers(exec_text, command, sizeof(command), unit->name) != 0) {
        fprintf(stderr, "[service_manager] Cannot expand specifiers in ExecStart for %s\n", unit_name_or_unknown(unit));
        return -1;
    }

    int pipefd[2] = { -1, -1 };
    if (kind == TYPE_EXEC && pipe2(pipefd, O_CLOEXEC) < 0) {
        perror("pipe2");
        return -1;
    }

    /* Sockets held for this service by socket activation (LISTEN_FDS protocol). */
    enum { MAX_LISTEN_FDS = 16 };
    int listen_fds[MAX_LISTEN_FDS];
    const char *listen_names[MAX_LISTEN_FDS];
    int n_listen = fd_provider ? fd_provider(unit, listen_fds, listen_names, MAX_LISTEN_FDS) : 0;
    if (n_listen < 0 || n_listen > MAX_LISTEN_FDS)
        n_listen = 0;
    char listen_name_list[MAX_LISTEN_FDS * 66] = "";
    for (int i = 0; i < n_listen; i++) {
        size_t used = strlen(listen_name_list);
        snprintf(listen_name_list + used, sizeof(listen_name_list) - used, "%s%s", i ? ":" : "",
                 listen_names[i] && listen_names[i][0] ? listen_names[i] : "unknown");
    }

    if (unit_stdio_wants_socket(unit) && spawn_connection_fd(unit) < 0) {
        fprintf(stderr, "[service_manager] %s: StandardInput/Output=socket needs an Accept=yes connection; not starting\n",
                unit_name_or_unknown(unit));
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }

    logging_prepare(unit);
    cgroup_prepare(unit);
    pid_t pid = fork();
    if (pid == 0) {
        if (pipefd[0] >= 0)
            close(pipefd[0]);
        setpgid(0, 0);   /* own process group, so stop/restart can signal the whole service */
        cgroup_enter(unit);
        apply_unit_environment(unit);
        if (apply_unit_stdio(unit) < 0) {
            int err = errno;
            if (pipefd[1] >= 0) {
                ssize_t w = write(pipefd[1], &err, sizeof(err));
                (void)w;
            }
            _exit(127);
        }
        if (apply_unit_exec_context(unit, prefix.flags) < 0) {
            int err = errno;
            if (pipefd[1] >= 0) {
                ssize_t w = write(pipefd[1], &err, sizeof(err));
                (void)w;
            }
            _exit(127);
        }
        if (n_listen > 0) {
            /* Keep the exec-status pipe out of the way of fds 3.., then move the sockets there
             * (dup2 clears FD_CLOEXEC) via a safe range so overlapping numbers cannot clobber each other. */
            if (pipefd[1] >= 0) {
                int moved = fcntl(pipefd[1], F_DUPFD_CLOEXEC, 3 + 2 * n_listen);
                if (moved >= 0)
                    pipefd[1] = moved;
            }
            int tmp[MAX_LISTEN_FDS];
            for (int i = 0; i < n_listen; i++)
                tmp[i] = fcntl(listen_fds[i], F_DUPFD, 3 + n_listen);
            for (int i = 0; i < n_listen; i++) {
                if (tmp[i] >= 0) {
                    dup2(tmp[i], 3 + i);
                    close(tmp[i]);
                }
            }
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", (int)getpid());
            setenv("LISTEN_PID", buf, 1);
            snprintf(buf, sizeof(buf), "%d", n_listen);
            setenv("LISTEN_FDS", buf, 1);
            setenv("LISTEN_FDNAMES", listen_name_list, 1);
        }
        if ((kind == TYPE_NOTIFY || unit->watchdog_sec[0]) && notify_path)
            setenv("NOTIFY_SOCKET", notify_path, 1);
        if (unit->watchdog_sec[0]) {
            uint64_t wd = watchdog_limit_usec(unit);
            if (wd) {
                char wb[32];
                snprintf(wb, sizeof(wb), "%" PRIu64, wd);
                setenv("WATCHDOG_USEC", wb, 1);
                snprintf(wb, sizeof(wb), "%d", (int)getpid());
                setenv("WATCHDOG_PID", wb, 1);
            }
        }
        int err = exec_replace_process_flags(command, prefix.flags);
        if (pipefd[1] >= 0) {
            ssize_t w = write(pipefd[1], &err, sizeof(err));
            (void)w;
        }
        _exit(127);
    }

    if (pid < 0) {
        perror("fork failed");
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }

    setpgid(pid, pid);   /* also from the parent: whichever runs first wins, both agree */

    if (pipefd[0] >= 0) {
        close(pipefd[1]);
        /* The write end is close-on-exec: EOF means exec() succeeded, an int means it failed. */
        int err = 0;
        ssize_t n;
        while ((n = read(pipefd[0], &err, sizeof(err))) < 0 && errno == EINTR)
            ;
        close(pipefd[0]);
        if (n == (ssize_t)sizeof(err)) {
            fprintf(stderr, "[service_manager] Failed to execute %s: %s\n", unit_name_or_unknown(unit), strerror(err));
            /* The child exits 127 on its own; it is reaped like any other main process. */
            entry->pid = pid;
            entry->pgid = pid;
            entry->kill_pgid = pid;
            return -2;
        }
    }

    entry->pid = pid;
    entry->pgid = pid;
    entry->kill_pgid = pid;
    return 0;
}

/* ---- Type=forking ------------------------------------------------------------- */

/* Read PIDFile=. Returns the pid (> 1) of a live process, or -1. */
static pid_t read_pid_file(const Unit *unit) {
    if (!unit->pid_file[0])
        return -1;
    FILE *f = fopen(unit->pid_file, "r");
    if (!f)
        return -1;
    long v = 0;
    int ok = fscanf(f, "%ld", &v) == 1;
    fclose(f);
    if (!ok || v <= 1 || v > 4194304)
        return -1;
    if (kill((pid_t)v, 0) < 0 && errno != EPERM)
        return -1;
    return (pid_t)v;
}

/* No PIDFile=: take a process that is still in the group the parent created. */
static pid_t guess_group_member(pid_t pgid) {
    DIR *d = opendir("/proc");
    if (!d)
        return -1;
    pid_t found = -1;
    struct dirent *de;
    while ((de = readdir(d))) {
        char *end;
        long v = strtol(de->d_name, &end, 10);
        if (*end || v <= 1 || (pid_t)v == pgid)
            continue;
        if (getpgid((pid_t)v) == pgid && (found < 0 || (pid_t)v < found))
            found = (pid_t)v;
    }
    closedir(d);
    return found;
}

static int on_pid_poll(sd_event_source *s, uint64_t usec, void *userdata);

/* True if `pid` is a direct child of the manager (so SIGCHLD reports its exit). */
static int is_our_child(pid_t pid) {
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');          /* comm may contain spaces and parentheses */
    int ppid = 0;
    char state;
    if (!rp || sscanf(rp + 1, " %c %d", &state, &ppid) != 2)
        return 0;
    return ppid == (int)getpid();
}

/* Poll the daemon's liveness when it is not our child (so no SIGCHLD will tell us). */
static void arm_pid_poll(ServiceEntry *entry, int ms) {
    cancel_source(&entry->pid_timer);
    if (!event)
        return;
    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0 ||
        sd_event_add_time(event, &entry->pid_timer, CLOCK_MONOTONIC, now + (uint64_t)ms * 1000, 0,
                          on_pid_poll, entry) < 0)
        entry->pid_timer = NULL;
}

static void forking_resolve(ServiceEntry *entry);

static int on_pid_poll(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    ServiceEntry *entry = userdata;
    sd_event_source_unref(s);
    entry->pid_timer = NULL;

    if (entry->phase == PHASE_START_READY) {     /* still waiting for PIDFile= to appear */
        forking_resolve(entry);
        return 0;
    }
    if (entry->state == SERVICE_ACTIVE && entry->pid > 0) {
        if (kill(entry->pid, 0) < 0 && errno == ESRCH) {
            fprintf(stderr, "[service_manager] %s (PID %d) is gone\n", unit_name_or_unknown(entry->unit), entry->pid);
            service_manager_reap_status(entry->pid, SYNTHETIC_FAILURE);
        } else {
            arm_pid_poll(entry, 500);
        }
    } else if (entry->pid > 0 && entry->phase == PHASE_STOP_WAIT) {
        if (kill(entry->pid, 0) < 0 && errno == ESRCH)
            service_manager_reap_status(entry->pid, 0);
        else
            arm_pid_poll(entry, 100);
    }
    return 0;
}

/* The forking parent exited successfully: find the daemon, then run ExecStartPost=. */
static void forking_resolve(ServiceEntry *entry) {
    pid_t pid = read_pid_file(entry->unit);
    if (pid < 0 && !entry->unit->pid_file[0])
        pid = guess_group_member(entry->pgid);

    if (pid < 0) {
        if (entry->unit->pid_file[0] && event) {
            arm_pid_poll(entry, 100);            /* the file may still be written; TimeoutStartSec= bounds this */
            return;
        }
        start_failed(entry, SYNTHETIC_FAILURE,
                     entry->unit->pid_file[0] ? "PIDFile= missing or stale"
                                              : "forked daemon not found (set PIDFile=)");
        return;
    }

    entry->pid = pid;
    pid_t pg = getpgid(pid);
    entry->pgid = pg > 0 ? pg : pid;
    entry->kill_pgid = entry->pgid;
    fprintf(stderr, "[service_manager] %s forked; main PID is %d\n", unit_name_or_unknown(entry->unit), pid);

    if (!is_our_child(pid))
        arm_pid_poll(entry, 500);                /* not our child: watch it ourselves */

    start_post(entry);
}

static void pre_done(void *ud, int failures);

/* ExecCondition= exited 1-254: the start is skipped; the job still succeeds, the unit stays inactive. */
static void condition_skipped(ServiceEntry *entry, const char *reason) {
    snprintf(entry->skip_reason, sizeof(entry->skip_reason), "%s", reason);
    fprintf(stderr, "[service_manager] Skipping %s: %s not met\n", unit_name_or_unknown(entry->unit), reason);
    cancel_seq(entry);
    cancel_source(&entry->start_timer);
    entry->phase = PHASE_NONE;
    entry->state = SERVICE_INACTIVE;
    entry->pid = -1;
    entry->stopping = 0;
    entry->mark_failed = 0;
    entry->start_failure = 0;
    emit(entry, SERVICE_EVENT_STARTED);
    emit(entry, SERVICE_EVENT_STOPPED);
}

static void condition_done(void *ud, int failures) {
    ServiceEntry *entry = ud;
    entry->seq = NULL;

    if (failures == EXEC_SEQ_SKIPPED) {
        condition_skipped(entry, "ExecCondition=");
        return;
    }
    if (failures > 0) {
        start_failed(entry, SYNTHETIC_FAILURE, "ExecCondition failed");
        return;
    }

    int timeout = start_timeout_sec(entry->unit);
    if (service_kind(entry->unit) == TYPE_ONESHOT && !entry->unit->timeout_start_sec[0])
        timeout = 0;
    ExecSeq *s = NULL;
    if (exec_seq_start(entry->unit, &entry->unit->exec_start_pre, "ExecStartPre", timeout > 0 ? timeout : 3600, 1,
                       NULL, pre_done, entry, &s) < 0) {
        start_failed(entry, SYNTHETIC_FAILURE, "cannot run ExecStartPre");
        return;
    }
    if (s)
        entry->seq = s;
}

static void pre_done(void *ud, int failures) {
    ServiceEntry *entry = ud;
    entry->seq = NULL;

    if (failures > 0) {
        fprintf(stderr, "[service_manager] ExecStartPre of %s failed; not starting\n", unit_name_or_unknown(entry->unit));
        start_failed(entry, SYNTHETIC_FAILURE, "ExecStartPre failed");
        return;
    }

    ServiceKind kind = service_kind(entry->unit);
    int rc = spawn_main(entry, kind);
    if (rc == -2) {
        start_failed(entry, SYNTHETIC_FAILURE, "exec failed");
        return;
    }
    if (rc < 0) {
        start_failed(entry, SYNTHETIC_FAILURE, "cannot spawn");
        return;
    }

    fprintf(stderr, "[service_manager] Started %s (PID %d, start #%d)\n",
            unit_name_or_unknown(entry->unit), entry->pid, entry->restart_count);

    if (kind == TYPE_FORKING && !event) {      /* no loop to reap it: wait here */
        int status = 0;
        while (waitpid(entry->pid, &status, 0) < 0 && errno == EINTR)
            ;
        entry->pid = -1;
        entry->last_status = status;
        entry->phase = PHASE_START_READY;
        if (!status_is_success(entry->unit, status))
            start_failed(entry, status, "forking parent failed");
        else
            forking_resolve(entry);
        return;
    }
    if (kind == TYPE_NOTIFY) {
        entry->phase = PHASE_START_READY;      /* ready on READY=1 from the service */
        return;
    }
    if (kind == TYPE_DBUS) {
        entry->phase = PHASE_START_READY;      /* ready when BusName= appears on the bus */
        if (dbus_wait_for_name(entry) < 0)
            start_failed(entry, SYNTHETIC_FAILURE, "cannot watch the D-Bus name");
        return;
    }
    if (kind == TYPE_FORKING) {
        entry->phase = PHASE_START_READY;      /* ready when the parent has exited and the daemon is found */
        return;
    }

    if (kind == TYPE_ONESHOT) {
        entry->phase = PHASE_START_READY;      /* ready when the process has exited */
        if (!event) {                          /* no loop to reap it: wait here */
            int status = 0;
            pid_t pid = entry->pid;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            entry->pid = -1;
            entry->last_status = status;
            entry->pending_exit = 1;
            entry->pending_status = status;
            start_post(entry);
        }
        return;
    }

    start_post(entry);
}

static int begin_start(ServiceEntry *entry) {
    Unit *unit = entry->unit;

    if (!unit_field_is_nonempty(unit->exec_start, sizeof(unit->exec_start), "ExecStart", unit)) {
        entry->state = SERVICE_FAILED;
        return -1;
    }

    if (!start_limit_allows(entry)) {
        entry->state = SERVICE_FAILED;
        emit(entry, SERVICE_EVENT_START_FAILED);
        return -1;
    }

    cancel_source(&entry->restart_timer);
    cancel_source(&entry->kill_timer);
    entry->restart_count++;
    entry->state = SERVICE_STARTING;
    entry->phase = PHASE_START_PRE;
    entry->stopping = 0;
    entry->mark_failed = 0;
    entry->start_failure = 0;
    entry->pending_exit = 0;
    entry->remain_exited = 0;
    entry->status_text[0] = '\0';
    entry->pid = -1;
    entry->pgid = -1;

    entry->skip_reason[0] = '\0';

    char why[UNIT_VALUE_LEN + 16];
    if (!condition_list_holds(&unit->asserts, "Assert", why, sizeof(why))) {
        fprintf(stderr, "[service_manager] Assertion failed for %s: %s\n", unit_name_or_unknown(unit), why);
        entry->no_restart_once = 1;
        start_failed(entry, SYNTHETIC_FAILURE, "assertion failed");
        return 0;
    }
    if (!condition_list_holds(&unit->conditions, "Condition", why, sizeof(why))) {
        condition_skipped(entry, why);
        return 0;
    }

    int timeout = start_timeout_sec(unit);
    if (service_kind(unit) == TYPE_ONESHOT && !unit->timeout_start_sec[0])
        timeout = 0;                           /* oneshot: no start timeout unless configured */
    arm_timer(entry, &entry->start_timer, timeout, on_start_timeout);

    ExecSeq *s = NULL;
    if (exec_seq_start(unit, &unit->exec_condition, "ExecCondition", timeout > 0 ? timeout : 3600, 1, NULL,
                       condition_done, entry, &s) < 0) {
        start_failed(entry, SYNTHETIC_FAILURE, "cannot run ExecCondition");
        return 0;
    }
    if (s)
        entry->seq = s;
    return 0;
}

/* A start step failed: tear the service down and fail the unit (Restart= still applies). */
static void start_failed(ServiceEntry *entry, int status, const char *why) {
    fprintf(stderr, "[service_manager] Start of %s failed: %s\n", unit_name_or_unknown(entry->unit), why);

    cancel_seq(entry);
    cancel_source(&entry->start_timer);
    entry->pending_exit = 0;
    entry->stopping = 1;
    entry->mark_failed = 1;
    entry->start_failure = 1;
    entry->last_status = status;
    cancel_source(&entry->watchdog_timer);
    entry->state = SERVICE_STOPPING;

    if (entry->pid > 0) {
        /* Wait for the reap (service_manager_reap_status) before running ExecStopPost=. */
        entry->phase = PHASE_STOP_WAIT;
        signal_entry(entry, SIGKILL);
        return;
    }
    begin_stop_post(entry);
}

/* ---- stopping ---------------------------------------------------------------- */

static void stop_post_done(void *ud, int failures) {
    (void)failures;
    ServiceEntry *entry = ud;
    entry->seq = NULL;
    finalize(entry);
}

static void begin_stop_post(ServiceEntry *entry) {
    entry->phase = PHASE_STOP_POST;

    char code[16];
    ExecContext ctx = { 0 };
    int status = entry->last_status;
    int success = !entry->mark_failed;
    if (WIFEXITED(status)) {
        snprintf(code, sizeof(code), "%d", WEXITSTATUS(status));
        ctx.exit_code = "exited";
        ctx.exit_status = code;
        ctx.service_result = success ? "success" : "exit-code";
    } else if (WIFSIGNALED(status)) {
        snprintf(code, sizeof(code), "%d", WTERMSIG(status));
        ctx.exit_code = "killed";
        ctx.exit_status = code;
        ctx.service_result = success ? "success" : "signal";
    } else {
        ctx.service_result = success ? "success" : "exit-code";
    }

    if (entry->pgid <= 0) {                /* never spawned: nothing to clean up */
        finalize(entry);
        return;
    }

    ExecSeq *s = NULL;
    if (exec_seq_start(entry->unit, &entry->unit->exec_stop_post, "ExecStopPost", stop_timeout_sec(entry->unit),
                       0, &ctx, stop_post_done, entry, &s) < 0) {
        finalize(entry);
        return;
    }
    if (s)
        entry->seq = s;
}

/* Everything is down: settle the final state, report it, and apply Restart=. */
static void finalize(ServiceEntry *entry) {
    int was_start_failure = entry->start_failure;
    int user_stop = entry->stopping && !entry->start_failure;
    int was_watchdog = entry->watchdog_fired;
    entry->watchdog_fired = 0;
    cancel_source(&entry->watchdog_timer);
    if (entry->bus_slot) {
        sd_bus_slot_unref(entry->bus_slot);
        entry->bus_slot = NULL;
    }

    cancel_seq(entry);
    cancel_source(&entry->start_timer);
    entry->phase = PHASE_NONE;
    entry->pid = -1;
    entry->state = entry->mark_failed ? SERVICE_FAILED : SERVICE_INACTIVE;
    entry->remain_exited = 0;
    entry->pending_exit = 0;
    entry->start_failure = 0;
    int failed = entry->mark_failed;
    int stopping = entry->stopping;
    int status = entry->last_status;
    entry->mark_failed = 0;
    entry->stopping = 0;

    fprintf(stderr, "[service_manager] %s is now %s\n", unit_name_or_unknown(entry->unit),
            service_state_name(entry->state));
    if (user_stop)
        fprintf(stderr, "[service_manager] Stopped %s (now %s)\n", unit_name_or_unknown(entry->unit),
                service_state_name(entry->state));

    emit(entry, was_start_failure ? SERVICE_EVENT_START_FAILED : SERVICE_EVENT_STOPPED);

    /* Restart= applies to unexpected endings and failed starts, never to a requested stop. */
    (void)failed; (void)stopping;
    int allow_restart = !entry->no_restart_once;
    entry->no_restart_once = 0;
    if (allow_restart && !user_stop && entry->phase == PHASE_NONE && entry->state != SERVICE_ACTIVE &&
        !entry->restart_timer && restart_policy_allows(entry->unit, status, was_watchdog))
        schedule_restart(entry);

    exec_cleanup_runtime_directories(entry->unit, entry->restart_timer != NULL);
}

/* The main process ended on its own (not because of a stop request or failed start). */
static void handle_exit(ServiceEntry *entry, int status) {
    int success = status_is_success(entry->unit, status);
    entry->last_status = status;
    entry->pid = -1;
    entry->mark_failed = success ? 0 : 1;
    entry->stopping = 0;
    entry->state = success ? SERVICE_INACTIVE : SERVICE_FAILED;
    begin_stop_post(entry);
}

static void stop_exec_done(void *ud, int failures) {
    (void)failures;
    ServiceEntry *entry = ud;
    entry->seq = NULL;

    if (entry->pid <= 0) {                    /* it exited (or never ran) meanwhile */
        begin_stop_post(entry);
        return;
    }

    fprintf(stderr, "[service_manager] Stop requested: sending SIGTERM to %s (PID %d)\n",
            unit_name_or_unknown(entry->unit), entry->pid);
    entry->phase = PHASE_STOP_WAIT;
    signal_entry(entry, SIGTERM);
    if (!is_our_child(entry->pid))
        arm_pid_poll(entry, 100);
    arm_timer(entry, &entry->kill_timer, stop_timeout_sec(entry->unit), on_kill_timer);
}

int service_manager_stop(Unit *unit) {
    ServiceEntry *entry = find_entry(unit);
    if (!entry)
        return 1;

    /* A pending Restart= delay: cancel it. */
    if (entry->phase == PHASE_NONE && entry->state == SERVICE_STARTING && entry->restart_timer) {
        cancel_source(&entry->restart_timer);
        entry->state = SERVICE_INACTIVE;
        fprintf(stderr, "[service_manager] Cancelled pending restart of %s\n", unit_name_or_unknown(unit));
        emit(entry, SERVICE_EVENT_STOPPED);
        return 0;
    }

    if (entry->phase == PHASE_STOP_PRE || entry->phase == PHASE_STOP_WAIT || entry->phase == PHASE_STOP_POST)
        return 0;                              /* already on its way down; STOPPED follows */

    if (entry->phase == PHASE_NONE && entry->state != SERVICE_ACTIVE)
        return 1;

    cancel_seq(entry);
    cancel_source(&entry->start_timer);
    entry->pending_exit = 0;
    entry->stopping = 1;
    cancel_source(&entry->watchdog_timer);
    entry->state = SERVICE_STOPPING;
    entry->phase = PHASE_STOP_PRE;

    ExecContext ctx = { .main_pid = entry->pid };
    ExecSeq *s = NULL;
    if (entry->pid > 0 || entry->remain_exited) {
        if (exec_seq_start(unit, &unit->exec_stop, "ExecStop", stop_timeout_sec(unit), 0, &ctx,
                           stop_exec_done, entry, &s) < 0)
            stop_exec_done(entry, 0);
        else if (s)
            entry->seq = s;
    } else {
        stop_exec_done(entry, 0);
    }
    return 0;
}

/* ---- reaping --------------------------------------------------------------------- */

void service_manager_reap_status(pid_t pid, int status) {
    if (exec_seq_reap(pid, status))
        return;

    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *entry = &service_table[i];
        if (entry->pid != pid)
            continue;

        if (WIFEXITED(status)) {
            fprintf(stderr, "[service_manager] Reaped %s (PID %d, exit %d)\n",
                    unit_name_or_unknown(entry->unit), pid, WEXITSTATUS(status));
        } else if (WIFSIGNALED(status)) {
            fprintf(stderr, "[service_manager] Reaped %s (PID %d, signal %d)\n",
                    unit_name_or_unknown(entry->unit), pid, WTERMSIG(status));
        }

        entry->pid = -1;

        switch (entry->phase) {
        case PHASE_START_READY:        /* Type=oneshot finished / Type=forking parent exited */
            entry->last_status = status;
            if (service_kind(entry->unit) == TYPE_NOTIFY) {
                start_failed(entry, status, "exited before sending READY=1");
                return;
            }
            if (service_kind(entry->unit) == TYPE_DBUS) {
                start_failed(entry, status, "exited before acquiring its BusName=");
                return;
            }
            if (service_kind(entry->unit) == TYPE_FORKING) {
                if (!status_is_success(entry->unit, status))
                    start_failed(entry, status, "forking parent failed");
                else
                    forking_resolve(entry);
                return;
            }
            entry->pending_exit = 1;
            entry->pending_status = status;
            start_post(entry);
            return;
        case PHASE_START_POST:         /* died while ExecStartPost= runs: decided when it ends */
            entry->last_status = status;
            entry->pending_exit = 1;
            entry->pending_status = status;
            return;
        case PHASE_STOP_PRE:           /* exited by itself while ExecStop= runs: continue when it ends */
            entry->last_status = status;
            return;
        case PHASE_STOP_WAIT:
            if (!entry->start_failure)
                entry->last_status = status;
            begin_stop_post(entry);
            return;
        case PHASE_STOP_POST:
        case PHASE_START_PRE:
            entry->last_status = status;
            return;
        case PHASE_NONE:
        default:
            handle_exit(entry, status);
            return;
        }
    }
}

void service_manager_reap(pid_t pid) {
    service_manager_reap_status(pid, 0);
}

/* ---- public start ------------------------------------------------------------------ */

int service_manager_start(Unit *unit) {
    if (!unit) {
        fprintf(stderr, "[service_manager] Cannot start a NULL unit\n");
        return -1;
    }

    if (unit->type != UNIT_SERVICE ||
        !unit_field_is_nonempty(unit->exec_start, sizeof(unit->exec_start), "ExecStart", unit)) {
        fprintf(stderr, "[service_manager] Not a valid service unit\n");
        return -1;
    }

    if (strstr(unit->name, "@.service")) {
        fprintf(stderr, "[service_manager] %s is a template unit and cannot be started directly\n",
                unit_name_or_unknown(unit));
        return -1;
    }

    ServiceEntry *entry = find_entry(unit);
    if (entry) {
        if (entry->state == SERVICE_ACTIVE) {
            fprintf(stderr, "[service_manager] Service %s already active, not starting duplicate\n",
                    unit_name_or_unknown(unit));
            return 1;
        }
        if (entry->phase == PHASE_START_PRE || entry->phase == PHASE_START_READY || entry->phase == PHASE_START_POST)
            return 2;
        if (entry->phase != PHASE_NONE) {
            fprintf(stderr, "[service_manager] Service %s is still stopping\n", unit_name_or_unknown(unit));
            return -1;
        }
        return begin_start(entry);
    }

    const CoreinitdConfig *config = coreinitd_config_get();
    size_t max_services = config ? config->max_services : COREINITD_MAX_SERVICES_CAPACITY;
    if (max_services > COREINITD_MAX_SERVICES_CAPACITY) {
        fprintf(stderr, "[service_manager] Configured max_services=%zu exceeds compiled capacity %d; clamping\n",
                max_services, COREINITD_MAX_SERVICES_CAPACITY);
        max_services = COREINITD_MAX_SERVICES_CAPACITY;
    }

    if (service_count >= max_services) {
        fprintf(stderr, "[service_manager] Service table full (%zu)\n", max_services);
        return -1;
    }

    ServiceEntry *new_entry = NULL;
    for (size_t i = 0; i < service_count && !new_entry; i++)       /* reuse a released slot */
        if (!service_table[i].unit)
            new_entry = &service_table[i];
    if (!new_entry)
        new_entry = &service_table[service_count++];
    *new_entry = (ServiceEntry){ .unit = unit, .pid = -1, .pgid = -1, .kill_pgid = -1,
                                 .state = SERVICE_INACTIVE, .phase = PHASE_NONE };
    return begin_start(new_entry);
}

/* ---- status ---------------------------------------------------------------------- */

void service_manager_status(void) {
    for (size_t i = 0; i < service_count; i++) {
        if (!service_table[i].unit)
            continue;
        printf("%s\tPID %d\t%s\trestarts %d\n",
               unit_name_or_unknown(service_table[i].unit),
               service_table[i].pid,
               service_state_name(service_table[i].state),
               service_table[i].restart_count > 0 ? service_table[i].restart_count - 1 : 0);
    }
}

int service_manager_is_active(const Unit *unit) {
    ServiceEntry *e = find_entry((Unit *)unit);
    return e && e->state == SERVICE_ACTIVE;
}

int service_manager_is_busy(const Unit *unit) {
    ServiceEntry *e = find_entry((Unit *)unit);
    return e && (e->state == SERVICE_ACTIVE || e->phase != PHASE_NONE || e->restart_timer);
}

int service_manager_state_text(const Unit *unit, char *buf, size_t len, int *active) {
    if (active)
        *active = 0;
    if (!buf || len == 0)
        return 1;

    ServiceEntry *entry = find_entry((Unit *)unit);
    if (!entry) {
        snprintf(buf, len, "inactive (never started)");
        return 1;
    }

    char last[64] = "";
    if (entry->restart_count > 0 && entry->pid <= 0) {
        if (WIFEXITED(entry->last_status))
            snprintf(last, sizeof(last), ", last exit %d", WEXITSTATUS(entry->last_status));
        else if (WIFSIGNALED(entry->last_status))
            snprintf(last, sizeof(last), ", last killed by signal %d", WTERMSIG(entry->last_status));
    }

    int restarts = entry->restart_count > 0 ? entry->restart_count - 1 : 0;

    switch (entry->state) {
        case SERVICE_ACTIVE:
            if (active)
                *active = 1;
            if (entry->pid <= 0)
                snprintf(buf, len, "active (exited), %d restart(s)", restarts);
            else
            {
                snprintf(buf, len, "active (running), PID %d, %d restart(s)", entry->pid, restarts);
                size_t used = strlen(buf);
                if (entry->status_text[0] && used + 12 < len)
                    snprintf(buf + used, len - used, ", status: %s", entry->status_text);
            }
            break;
        case SERVICE_STOPPING:
            snprintf(buf, len, "deactivating (stopping), PID %d", entry->pid);
            break;
        case SERVICE_STARTING:
            if (entry->phase == PHASE_NONE)
                snprintf(buf, len, "activating (waiting to restart), %d restart(s)%s", restarts, last);
            else
                snprintf(buf, len, "activating (starting), PID %d", entry->pid);
            break;
        case SERVICE_FAILED:
            snprintf(buf, len, "failed, %d restart(s)%s", restarts, last);
            break;
        case SERVICE_INACTIVE:
        default:
            if (entry->skip_reason[0])
                snprintf(buf, len, "inactive (dead), skipped: %s not met", entry->skip_reason);
            else
                snprintf(buf, len, "inactive (dead), %d restart(s)%s", restarts, last);
            break;
    }

    return 0;
}

/* ---- reload ------------------------------------------------------------------------ */

typedef struct {
    ServiceEntry *entry;
    ServiceReloadDone done;
    void *userdata;
} ReloadCtx;

static void reload_seq_done(void *ud, int failures) {
    ReloadCtx *rc = ud;
    rc->entry->reload_seq = NULL;
    if (rc->done)
        rc->done(rc->entry->unit, failures ? -1 : 0, rc->userdata);
    free(rc);
}

int service_manager_reload(Unit *unit, ServiceReloadDone done, void *userdata) {
    ServiceEntry *entry = find_entry(unit);
    if (!entry || entry->state != SERVICE_ACTIVE || entry->pid <= 0)
        return 1;
    if (unit->exec_reload.count == 0)
        return 2;
    if (entry->reload_seq)
        return -1;

    ReloadCtx *rc = calloc(1, sizeof(*rc));
    if (!rc)
        return -1;
    rc->entry = entry;
    rc->done = done;
    rc->userdata = userdata;

    ExecContext ctx = { .main_pid = entry->pid };
    ExecSeq *s = NULL;
    if (exec_seq_start(unit, &unit->exec_reload, "ExecReload", start_timeout_sec(unit), 1, &ctx,
                       reload_seq_done, rc, &s) < 0) {
        free(rc);
        return -1;
    }
    if (s)
        entry->reload_seq = s;
    return 0;
}

/* Forget an idle service (used for per-connection instances): frees its table slot.
 * Returns 0, or -1 if it is still running/starting/stopping. */
int service_manager_release(Unit *unit) {
    ServiceEntry *entry = find_entry(unit);
    if (!entry)
        return 0;
    if (entry->state == SERVICE_ACTIVE || entry->phase != PHASE_NONE || entry->restart_timer || entry->pid > 0)
        return -1;

    if (entry->kill_pgid > 0 && strcasecmp(unit->kill_mode, "process") != 0 && kill(-entry->kill_pgid, 0) == 0)
        kill(-entry->kill_pgid, SIGKILL);            /* leftovers of the instance's process group */
    if (strcasecmp(unit->kill_mode, "process") != 0)
        cgroup_kill(unit, SIGKILL);
    cgroup_release(unit);
    cancel_seq(entry);
    cancel_source(&entry->start_timer);
    cancel_source(&entry->kill_timer);
    cancel_source(&entry->restart_timer);
    cancel_source(&entry->pid_timer);
    *entry = (ServiceEntry){ .unit = NULL, .pid = -1, .pgid = -1, .kill_pgid = -1 };
    return 0;
}

/* ---- sd_notify ------------------------------------------------------------------------ */

static int accepts_notify(const Unit *unit) {
    return strcasecmp(unit->type_name, "notify") == 0 || unit->watchdog_sec[0];
}

static int notify_sender_matches(const ServiceEntry *entry, pid_t sender) {
    const char *access = entry->unit->notify_access;
    if (strcasecmp(access, "none") == 0)
        return 0;
    if (entry->pid == sender)
        return 1;
    if (strcasecmp(access, "all") == 0 && entry->pgid > 0 && getpgid(sender) == entry->pgid)
        return 1;
    return 0;
}

void service_manager_notify(pid_t sender, uid_t sender_uid, const char *message) {
    ServiceEntry *entry = NULL;
    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *e = &service_table[i];
        if (e->unit && accepts_notify(e->unit) && notify_sender_matches(e, sender)) {
            entry = e;
            break;
        }
    }
    /*
     * A short-lived helper (systemd-notify style) can be gone before its datagram is handled, so its
     * PID can no longer be attributed to a service. Accept such a message only when it is
     * unambiguous: the sender really vanished, runs as the manager's user (or root), and exactly one
     * NotifyAccess=all Type=notify service is still waiting for READY=1.
     */
    if (!entry && message && kill(sender, 0) < 0 && errno == ESRCH &&
        (sender_uid == geteuid() || sender_uid == 0)) {
        ServiceEntry *only = NULL;
        int candidates = 0;
        for (size_t i = 0; i < service_count; i++) {
            ServiceEntry *e = &service_table[i];
            if (e->unit && strcasecmp(e->unit->type_name, "notify") == 0 &&
                strcasecmp(e->unit->notify_access, "all") == 0 && e->phase == PHASE_START_READY) {
                only = e;
                candidates++;
            }
        }
        if (candidates == 1)
            entry = only;
    }
    if (!entry || !message)
        return;

    char *copy = strdup(message);
    if (!copy)
        return;
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strcmp(line, "READY=1") == 0) {
            if (entry->phase == PHASE_START_READY && entry->pid > 0) {
                fprintf(stderr, "[service_manager] %s sent READY=1\n", unit_name_or_unknown(entry->unit));
                start_post(entry);
            }
        } else if (strncmp(line, "MAINPID=", 8) == 0) {
            char *end;
            long v = strtol(line + 8, &end, 10);
            if (*end == '\0' && v > 1 && v <= 4194304 && kill((pid_t)v, 0) == 0 &&
                (entry->state == SERVICE_ACTIVE || entry->phase == PHASE_START_READY ||
                 entry->phase == PHASE_START_POST)) {
                entry->pid = (pid_t)v;
                pid_t pg = getpgid((pid_t)v);
                if (pg > 0) {
                    entry->pgid = pg;
                    entry->kill_pgid = pg;
                }
                if (!is_our_child(entry->pid) && entry->state == SERVICE_ACTIVE)
                    arm_pid_poll(entry, 500);
                fprintf(stderr, "[service_manager] %s: main PID is now %ld\n", unit_name_or_unknown(entry->unit), v);
            }
        } else if (strcmp(line, "WATCHDOG=1") == 0) {
            if (entry->state == SERVICE_ACTIVE)
                watchdog_arm(entry);
        } else if (strcmp(line, "WATCHDOG=trigger") == 0) {
            if (entry->state == SERVICE_ACTIVE) {
                entry->watchdog_usec = 1;
                watchdog_arm(entry);
            }
        } else if (strncmp(line, "WATCHDOG_USEC=", 14) == 0) {
            char *end;
            unsigned long long v = strtoull(line + 14, &end, 10);
            if (*end == '\0' && v > 0) {
                entry->watchdog_usec = v;
                if (entry->state == SERVICE_ACTIVE)
                    watchdog_arm(entry);
            }
        } else if (strncmp(line, "STATUS=", 7) == 0) {
            snprintf(entry->status_text, sizeof(entry->status_text), "%s", line + 7);
        }
    }
    free(copy);
}

/* ---- registry / emergency shutdown ---------------------------------------------------- */

static Unit *known_units = NULL;
static size_t known_count = 0;       /* capacity of the array */
static size_t loaded_count = 0;      /* units read from files; instances live after them */

void service_manager_set_registry(Unit *units, size_t loaded, size_t capacity) {
    known_units = units;
    loaded_count = loaded;
    known_count = capacity < loaded ? loaded : capacity;
    dependency_set_instantiator(units ? service_manager_instantiate : NULL);
}

void service_manager_set_units(Unit *units, size_t count) {
    service_manager_set_registry(units, count, count);
}

/* ---- template instances ----------------------------------------------------------- */

static sd_event_source *gc_source = NULL;

int service_manager_is_failed(const Unit *unit) {
    ServiceEntry *e = find_entry((Unit *)unit);
    return e && e->state == SERVICE_FAILED;
}

int service_manager_free_instance(Unit *unit) {
    if (!unit || unit->instance == 0 || unit < known_units + loaded_count || unit >= known_units + known_count)
        return -1;
    if (job_unit_in_use(unit) || service_manager_release(unit) < 0)
        return -1;
    memset(unit, 0, sizeof(*unit));
    unit->type = UNIT_UNKNOWN;
    return 0;
}

void service_manager_gc_instances(int failed_too) {
    for (size_t i = loaded_count; i < known_count; i++) {
        Unit *u = &known_units[i];
        if (u->name[0] && u->instance == 1 && (failed_too || !service_manager_is_failed(u)))
            service_manager_free_instance(u);
    }
}

static int on_gc(sd_event_source *s, void *ud) {
    (void)ud;
    sd_event_source_unref(s);
    gc_source = NULL;
    service_manager_gc_instances(0);
    return 0;
}

static void schedule_gc(void) {
    if (!gc_source && event)
        sd_event_add_defer(event, &gc_source, on_gc, NULL);
}

static const char *path_base(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

Unit *service_manager_instantiate(const char *name) {
    if (!known_units || !name || !*name)
        return NULL;

    char base[128];
    const char *b = path_base(name);
    size_t bl = strlen(b);
    if (bl == 0 || bl + sizeof(".service") > sizeof(base))
        return NULL;
    memcpy(base, b, bl + 1);
    if (!strchr(b, '.'))
        memcpy(base + bl, ".service", sizeof(".service"));
    size_t blen = strlen(base);
    if (blen < 9 || strcmp(base + blen - 8, ".service") != 0)
        return NULL;

    char *at = strchr(base, '@');
    if (!at || at == base || at[1] == '.' || at[1] == '\0' || strchr(at + 1, '@'))
        return NULL;                                     /* not foo@bar.service */
    for (const char *c = at + 1; c < base + blen - 8; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              *c == ':' || *c == '_' || *c == '.' || *c == '-' || *c == '\\'))
            return NULL;

    char tmpl_name[160];
    snprintf(tmpl_name, sizeof(tmpl_name), "%.*s@.service", (int)(at - base), base);

    Unit *tmpl = NULL;
    for (size_t i = 0; i < known_count; i++) {
        Unit *u = &known_units[i];
        if (!u->name[0])
            continue;
        if (strcmp(path_base(u->name), base) == 0)
            return u;                                    /* already exists */
        if (i < loaded_count && !tmpl && u->type == UNIT_SERVICE && strcmp(path_base(u->name), tmpl_name) == 0)
            tmpl = u;
    }
    if (!tmpl)
        return NULL;

    Unit *slot = NULL;
    for (int pass = 0; pass < 2 && !slot; pass++) {
        if (pass == 1)
            service_manager_gc_instances(1);
        for (size_t i = loaded_count; i < known_count; i++)
            if (!known_units[i].name[0]) {
                slot = &known_units[i];
                break;
            }
    }
    if (!slot) {
        fprintf(stderr, "[service_manager] No room for instance %s (limit %zu)\n", base, known_count - loaded_count);
        return NULL;
    }

    *slot = *tmpl;
    const char *tb = path_base(tmpl->name);
    size_t dirlen = (size_t)(tb - tmpl->name);
    if (dirlen + blen >= sizeof(slot->name)) {
        memset(slot, 0, sizeof(*slot));
        slot->type = UNIT_UNKNOWN;
        return NULL;
    }
    memcpy(slot->name, tmpl->name, dirlen);               /* length checked above */
    memcpy(slot->name + dirlen, base, blen + 1);
    slot->socket_unit[0] = '\0';
    slot->instance = 1;
    fprintf(stderr, "[service_manager] Instantiated %s from %s\n", base, tmpl_name);
    schedule_gc();
    return slot;
}

Unit *service_manager_units(size_t *count) {
    if (count)
        *count = known_count;
    return known_units;
}

/* Last-resort teardown that does not need the event loop: cancel everything, SIGTERM every
 * group, wait briefly, SIGKILL what is left. The orderly path is job_stop_all(). */
void service_manager_stop_all(void) {
    if (service_count == 0) {
        fprintf(stderr, "[service_manager] No services to stop\n");
        return;
    }

    fprintf(stderr, "[service_manager] Stopping %zu service(s)...\n", service_count);

    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *entry = &service_table[i];
        cancel_seq(entry);
        if (entry->reload_seq) {
            exec_seq_cancel(entry->reload_seq);
            entry->reload_seq = NULL;
        }
        cancel_source(&entry->start_timer);
        cancel_source(&entry->restart_timer);
        cancel_source(&entry->kill_timer);
        entry->stopping = 1;
        entry->phase = PHASE_STOP_WAIT;
        if (entry->pid > 0) {
            cancel_source(&entry->watchdog_timer);
        cancel_source(&entry->watchdog_timer);
    entry->state = SERVICE_STOPPING;
            signal_entry(entry, SIGTERM);
        }
    }

    for (int waited = 0; waited < 2000; waited += 20) {
        pid_t pid;
        int status;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
            for (size_t i = 0; i < service_count; i++)
                if (service_table[i].pid == pid)
                    service_table[i].pid = -1;
        int alive = 0;
        for (size_t i = 0; i < service_count; i++)
            if (service_table[i].pid > 0)
                alive = 1;
        if (!alive)
            break;
        usleep(20000);
    }

    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *entry = &service_table[i];
        if (entry->pid > 0)
            signal_entry(entry, SIGKILL);
        else if (entry->kill_pgid > 0 && strcasecmp(entry->unit->kill_mode, "process") != 0)
            kill(-entry->kill_pgid, SIGKILL);     /* stragglers of an exited wrapper */
        if (strcasecmp(entry->unit->kill_mode, "process") != 0)
            cgroup_kill(entry->unit, SIGKILL);
        entry->pid = -1;
        entry->phase = PHASE_NONE;
        if (entry->state == SERVICE_STOPPING || entry->state == SERVICE_ACTIVE)
            entry->state = SERVICE_INACTIVE;
    }

    pid_t pid;
    int status;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        ;
    fprintf(stderr, "[service_manager] All services stopped\n");
}
