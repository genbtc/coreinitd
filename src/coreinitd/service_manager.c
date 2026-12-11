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
#include <time.h>
#include <systemd/sd-event.h>
#include "config.h"
#include "event_loop.h"
#include "spawn_env.h"
#include "exec_hooks.h"
#include "dependency.h"

int parse_sec_to_int(const char *str, int *out);

static ServiceEntry service_table[COREINITD_MAX_SERVICES_CAPACITY];
static size_t service_count = 0;

typedef struct {
    ServiceEntry *entry;
} RestartJob;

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

static int list_contains_status(const UnitStringList *list, int code) {
    if (!list)
        return 0;

    char needle[32];
    snprintf(needle, sizeof(needle), "%d", code);

    size_t count = list->count;
    if (count > UNIT_LIST_MAX) {
        fprintf(stderr, "[service_manager] Unit string list count %zu exceeds capacity %d; clamping scan\n",
                count, UNIT_LIST_MAX);
        count = UNIT_LIST_MAX;
    }

    for (size_t i = 0; i < count; i++) {
        if (bounded_strlen(list->values[i], sizeof(list->values[i]), NULL) != 0) {
            fprintf(stderr, "[service_manager] Ignoring unterminated status list entry at index %zu\n", i);
            continue;
        }

        char buf[UNIT_VALUE_LEN];
        snprintf(buf, sizeof(buf), "%s", list->values[i]);

        char *saveptr = NULL;
        for (char *tok = strtok_r(buf, " \t,", &saveptr); tok; tok = strtok_r(NULL, " \t,", &saveptr)) {
            if (strcmp(tok, needle) == 0)
                return 1;
        }
    }

    return 0;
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

static int status_is_success(const Unit *unit, int status) {
    if (!unit)
        return 0;

    if (exec_start_ignores_failure(unit))
        return 1;

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        return code == 0 || list_contains_status(&unit->success_exit_status, code);
    }

    if (WIFSIGNALED(status))
        return list_contains_status(&unit->success_exit_status, WTERMSIG(status));

    return 0;
}

static int status_forces_restart(const Unit *unit, int status) {
    if (!unit)
        return 0;

    int code;
    if (WIFEXITED(status))
        code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        code = WTERMSIG(status);
    else
        return 0;

    return list_contains_status(&unit->restart_force_exit_status, code);
}

static int restart_policy_allows(const Unit *unit, int status) {
    if (!unit)
        return 0;

    size_t restart_len = 0;
    if (bounded_strlen(unit->restart, sizeof(unit->restart), &restart_len) != 0) {
        fprintf(stderr, "[service_manager] Restart policy for %s is not safely NUL-terminated; not restarting\n",
                unit_name_or_unknown(unit));
        return 0;
    }

    const char *policy = restart_len > 0 ? unit->restart : "no";

    if (status_forces_restart(unit, status))
        return 1;

    if (strcasecmp(policy, "no") == 0 || strcasecmp(policy, "false") == 0)
        return 0;
    if (strcasecmp(policy, "always") == 0)
        return 1;
    if (strcasecmp(policy, "on-failure") == 0)
        return !status_is_success(unit, status);
    if (strcasecmp(policy, "on-success") == 0)
        return status_is_success(unit, status);

    fprintf(stderr, "[service_manager] Unsupported Restart=%s for %s; not restarting\n",
            policy, unit_name_or_unknown(unit));
    return 0;
}

static int start_limit_allows(ServiceEntry *entry) {
    if (!entry || !entry->unit) {
        fprintf(stderr, "[service_manager] Cannot evaluate start limit for a NULL service entry\n");
        return 0;
    }

    int burst = entry->unit->start_limit_burst;
    if (burst <= 0)
        return 1;

    if (entry->restart_count < burst)
        return 1;

    fprintf(stderr, "[service_manager] Start limit hit for %s (StartLimitBurst=%d)\n",
            unit_name_or_unknown(entry->unit), burst);
    return 0;
}

/*
 * Signal a service. Each service runs in its own process group (see spawn_service), so by default
 * the whole group is signalled: the `sh -c` wrapper and everything it started die together
 * instead of being left behind. KillMode=process restricts the signal to the main PID.
 */
static void signal_service(const Unit *unit, pid_t pid, int sig) {
    if (pid <= 0)
        return;

    if (unit && strcasecmp(unit->kill_mode, "process") == 0) {
        kill(pid, sig);
        return;
    }

    /* ESRCH: the group is not set up yet (or is already gone); fall back to the main PID. */
    if (kill(-pid, sig) < 0 && errno == ESRCH)
        kill(pid, sig);
}

static int spawn_service(ServiceEntry *entry) {
    if (!entry || !entry->unit) {
        fprintf(stderr, "[service_manager] Cannot spawn service from a NULL entry or unit\n");
        return -1;
    }

    if (!unit_field_is_nonempty(entry->unit->exec_start, sizeof(entry->unit->exec_start), "ExecStart", entry->unit)) {
        entry->state = SERVICE_FAILED;
        entry->pid = -1;
        return -1;
    }

    if (!start_limit_allows(entry)) {
        entry->state = SERVICE_FAILED;
        entry->pid = -1;
        return -1;
    }

    if (entry->unit->exec_start_pre.count > 0 &&
        exec_run_list(entry->unit, &entry->unit->exec_start_pre, "ExecStartPre",
                      start_timeout_sec(entry->unit), 1, NULL) != 0) {
        fprintf(stderr, "[service_manager] ExecStartPre of %s failed; not starting\n",
                unit_name_or_unknown(entry->unit));
        entry->state = SERVICE_FAILED;
        entry->pid = -1;
        return -1;
    }

    ExecPrefix exec_prefix;
    const char *exec_text = exec_parse_prefix(entry->unit->exec_start, &exec_prefix);
    if (!*exec_text) {
        fprintf(stderr, "[service_manager] ExecStart of %s has no command\n", unit_name_or_unknown(entry->unit));
        entry->state = SERVICE_FAILED;
        entry->pid = -1;
        return -1;
    }

    char command[UNIT_VALUE_LEN * 4];
    if (expand_specifiers(exec_text, command, sizeof(command), entry->unit->name) != 0) {
        fprintf(stderr, "[service_manager] Cannot expand specifiers in ExecStart for %s\n",
                unit_name_or_unknown(entry->unit));
        entry->state = SERVICE_FAILED;
        entry->pid = -1;
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        if (bounded_strlen(entry->unit->exec_start, sizeof(entry->unit->exec_start), NULL) != 0) {
            fprintf(stderr, "[service_manager] Refusing to execute unterminated ExecStart for %s\n",
                    unit_name_or_unknown(entry->unit));
            _exit(127);
        }
        setpgid(0, 0);   /* own process group, so stop/restart can signal the whole service */
        apply_unit_environment(entry->unit);
        exec_replace_process(command);
        _exit(127);
    }

    if (pid < 0) {
        perror("fork failed");
        entry->state = SERVICE_FAILED;
        return -1;
    }

    setpgid(pid, pid);   /* also from the parent: whichever runs first wins, both agree */

    entry->pid = pid;
    entry->state = SERVICE_ACTIVE;
    entry->stopping = 0;
    entry->restart_count++;

    fprintf(stderr, "[service_manager] Started %s (PID %d, start #%d)\n",
            unit_name_or_unknown(entry->unit), pid, entry->restart_count);

    int post_timeout = entry->unit->timeout_start_sec[0] ? start_timeout_sec(entry->unit)
                                                         : EXEC_POST_TIMEOUT_SEC;
    if (entry->unit->exec_start_post.count > 0 &&
        exec_run_list(entry->unit, &entry->unit->exec_start_post, "ExecStartPost",
                      post_timeout, 0, NULL) != 0) {
        /* Like systemd: a failed ExecStartPost= takes the service down and fails the unit. */
        fprintf(stderr, "[service_manager] ExecStartPost of %s failed; stopping it\n",
                unit_name_or_unknown(entry->unit));
        entry->stopping = 1;
        entry->mark_failed = 1;
        entry->restart_after_stop = 0;
        entry->state = SERVICE_STOPPING;
        signal_service(entry->unit, pid, SIGKILL);
        return -1;
    }
    return 0;
}

static ServiceEntry *find_entry(Unit *unit) {
    if (!unit)
        return NULL;

    for (size_t i = 0; i < service_count; i++) {
        if (service_table[i].unit == unit)
            return &service_table[i];
    }
    return NULL;
}

static int on_restart_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    RestartJob *job = userdata;
    ServiceEntry *entry = job ? job->entry : NULL;

    sd_event_source_unref(s);
    free(job);

    /* Skip if stopped meanwhile, or a manual start already spawned the process. */
    if (!entry || !entry->unit || entry->stopping || entry->pid > 0)
        return 0;

    fprintf(stderr, "[service_manager] Restarting %s\n", unit_name_or_unknown(entry->unit));
    spawn_service(entry);
    return 0;
}

static void schedule_restart(ServiceEntry *entry) {
    if (!entry || !entry->unit) {
        fprintf(stderr, "[service_manager] Cannot schedule restart for a NULL service entry\n");
        return;
    }

    int delay = parse_seconds_or_default(entry->unit->restart_sec, sizeof(entry->unit->restart_sec), 1);

    if (!event) {
        fprintf(stderr, "[service_manager] No event loop available; cannot restart %s\n", unit_name_or_unknown(entry->unit));
        entry->state = SERVICE_FAILED;
        return;
    }

    RestartJob *job = calloc(1, sizeof(*job));
    if (!job) {
        fprintf(stderr, "[service_manager] Failed to allocate restart job for %s\n", unit_name_or_unknown(entry->unit));
        entry->state = SERVICE_FAILED;
        return;
    }
    job->entry = entry;

    uint64_t now;
    int r = sd_event_now(event, CLOCK_MONOTONIC, &now);
    if (r < 0) {
        fprintf(stderr, "[service_manager] Failed to read event clock for restart: %s\n", strerror(-r));
        free(job);
        entry->state = SERVICE_FAILED;
        return;
    }

    sd_event_source *source = NULL;
    r = sd_event_add_time(event, &source, CLOCK_MONOTONIC,
                          now + (uint64_t)delay * 1000000, 0,
                          on_restart_timer, job);
    if (r < 0) {
        fprintf(stderr, "[service_manager] Failed to schedule restart for %s: %s\n",
                unit_name_or_unknown(entry->unit), strerror(-r));
        free(job);
        entry->state = SERVICE_FAILED;
        return;
    }

    entry->state = SERVICE_STARTING;
    fprintf(stderr, "[service_manager] Scheduled restart for %s in %ds\n",
            unit_name_or_unknown(entry->unit), delay);
}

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

    ServiceEntry *entry = find_entry(unit);
    if (entry) {
        if (entry->pid > 0 && kill(entry->pid, 0) == 0) {
            fprintf(stderr, "[service_manager] Service %s already running (PID %d), not starting duplicate\n",
                    unit_name_or_unknown(unit), entry->pid);
            return 0;
        }

        if (entry->pid > 0) {
            fprintf(stderr, "[service_manager] Service %s stale PID %d is gone; marking inactive\n",
                    unit_name_or_unknown(unit), entry->pid);
            entry->pid = -1;
        }
        entry->state = SERVICE_INACTIVE;
        entry->stopping = 0;
        return spawn_service(entry);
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

    ServiceEntry *new_entry = &service_table[service_count++];
    *new_entry = (ServiceEntry){
        .unit = unit,
        .pid = -1,
        .state = SERVICE_INACTIVE,
        .last_status = 0,
        .restart_count = 0,
        .stopping = 0
    };

    return spawn_service(new_entry);
}

/* ExecStop=: runs while the main process is still alive, before it is signalled. */
static void run_exec_stop(ServiceEntry *entry) {
    if (!entry || !entry->unit || entry->pid <= 0 || entry->unit->exec_stop.count == 0)
        return;
    ExecContext ctx = { .main_pid = entry->pid };
    exec_run_list(entry->unit, &entry->unit->exec_stop, "ExecStop", stop_timeout_sec(entry->unit), 0, &ctx);
}

/* ExecStopPost=: runs once the main process has been reaped, whatever the outcome. */
static void run_exec_stop_post(ServiceEntry *entry, int status, int success) {
    if (!entry || !entry->unit || entry->unit->exec_stop_post.count == 0)
        return;

    char code[16];
    ExecContext ctx = { 0 };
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
    exec_run_list(entry->unit, &entry->unit->exec_stop_post, "ExecStopPost",
                  stop_timeout_sec(entry->unit), 0, &ctx);
}

void service_manager_reap_status(pid_t pid, int status) {
    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *entry = &service_table[i];
        if (entry->pid != pid)
            continue;

        entry->last_status = status;
        entry->pid = -1;

        if (entry->stopping) {
            entry->state = entry->mark_failed ? SERVICE_FAILED : SERVICE_INACTIVE;
            int was_failed = entry->mark_failed;
            entry->mark_failed = 0;
            fprintf(stderr, "[service_manager] Stopped %s (PID %d)\n", unit_name_or_unknown(entry->unit), pid);
            run_exec_stop_post(entry, status, !was_failed);
            if (entry->restart_after_stop) {
                entry->restart_after_stop = 0;
                entry->stopping = 0;
                fprintf(stderr, "[service_manager] Starting %s again (restart requested)\n",
                        unit_name_or_unknown(entry->unit));
                spawn_service(entry);
            }
            return;
        }

        int success = status_is_success(entry->unit, status);
        entry->state = success ? SERVICE_INACTIVE : SERVICE_FAILED;

        if (WIFEXITED(status)) {
            fprintf(stderr, "[service_manager] Reaped %s (PID %d, exit %d, %s)\n",
                    unit_name_or_unknown(entry->unit), pid, WEXITSTATUS(status), success ? "success" : "failure");
        } else if (WIFSIGNALED(status)) {
            fprintf(stderr, "[service_manager] Reaped %s (PID %d, signal %d, %s)\n",
                    unit_name_or_unknown(entry->unit), pid, WTERMSIG(status), success ? "success" : "failure");
        } else {
            fprintf(stderr, "[service_manager] Reaped %s (PID %d)\n", unit_name_or_unknown(entry->unit), pid);
        }

        run_exec_stop_post(entry, status, success);

        if (restart_policy_allows(entry->unit, status))
            schedule_restart(entry);

        return;
    }
}

void service_manager_reap(pid_t pid) {
    service_manager_reap_status(pid, 0);
}

void service_manager_status(void) {
    for (size_t i = 0; i < service_count; i++) {
        printf("%s\tPID %d\t%s\trestarts %d\n",
               unit_name_or_unknown(service_table[i].unit),
               service_table[i].pid,
               service_state_name(service_table[i].state),
               service_table[i].restart_count > 0 ? service_table[i].restart_count - 1 : 0);
    }
}

/* ---- manual control: stop / restart / state text ---------------------- */

typedef struct {
    ServiceEntry *entry;
    pid_t pid;
} KillJob;

static int on_kill_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    KillJob *job = userdata;

    sd_event_source_unref(s);

    if (job && job->entry && job->pid > 0) {
        const Unit *unit = job->entry->unit;
        int process_only = unit && strcasecmp(unit->kill_mode, "process") == 0;

        if (process_only) {
            /* Only the main PID: skip if it is gone (or already replaced by a newer start). */
            if (job->entry->pid == job->pid) {
                fprintf(stderr, "[service_manager] %s did not exit after SIGTERM, sending SIGKILL (PID %d)\n",
                        unit_name_or_unknown(unit), job->pid);
                kill(job->pid, SIGKILL);
            }
        } else if (kill(-job->pid, 0) == 0) {
            /* The wrapper may have exited while a child that ignores SIGTERM is still running. */
            fprintf(stderr, "[service_manager] %s still has processes after SIGTERM, sending SIGKILL to group %d\n",
                    unit_name_or_unknown(unit), job->pid);
            kill(-job->pid, SIGKILL);
        }
    }

    free(job);
    return 0;
}

/* Escalate to SIGKILL after TimeoutStopSec= (default 5s) if the process is still around. */
static void schedule_kill(ServiceEntry *entry) {
    if (!event || !entry || !entry->unit || entry->pid <= 0)
        return;

    int timeout = parse_seconds_or_default(entry->unit->timeout_stop_sec,
                                           sizeof(entry->unit->timeout_stop_sec), 5);

    KillJob *job = calloc(1, sizeof(*job));
    if (!job)
        return;
    job->entry = entry;
    job->pid = entry->pid;

    uint64_t now;
    if (sd_event_now(event, CLOCK_MONOTONIC, &now) < 0) {
        free(job);
        return;
    }

    sd_event_source *source = NULL;
    if (sd_event_add_time(event, &source, CLOCK_MONOTONIC,
                          now + (uint64_t)timeout * 1000000, 0, on_kill_timer, job) < 0) {
        free(job);
    }
}

int service_manager_stop(Unit *unit) {
    ServiceEntry *entry = find_entry(unit);
    if (!entry)
        return 1;

    if (entry->pid > 0) {
        entry->stopping = 1;
        entry->state = SERVICE_STOPPING;
        run_exec_stop(entry);
        fprintf(stderr, "[service_manager] Stop requested: sending SIGTERM to %s (PID %d)\n",
                unit_name_or_unknown(unit), entry->pid);
        signal_service(unit, entry->pid, SIGTERM);
        schedule_kill(entry);
        return 0;
    }

    /* Not running, but a restart may be pending: cancel it. */
    if (entry->state == SERVICE_STARTING) {
        entry->stopping = 1;
        entry->restart_after_stop = 0;
        entry->state = SERVICE_INACTIVE;
        fprintf(stderr, "[service_manager] Cancelled pending restart of %s\n", unit_name_or_unknown(unit));
        return 0;
    }

    return 1;
}

int service_manager_restart(Unit *unit) {
    ServiceEntry *entry = find_entry(unit);

    if (entry && entry->pid > 0) {
        entry->restart_after_stop = 1;
        return service_manager_stop(unit);
    }

    if (entry) {
        entry->stopping = 0;
        entry->restart_after_stop = 0;
    }
    return service_manager_start(unit);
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
            snprintf(buf, len, "active (running), PID %d, %d restart(s)", entry->pid, restarts);
            break;
        case SERVICE_STOPPING:
            snprintf(buf, len, "deactivating (stopping), PID %d", entry->pid);
            break;
        case SERVICE_STARTING:
            snprintf(buf, len, "activating (waiting to restart), %d restart(s)%s", restarts, last);
            break;
        case SERVICE_FAILED:
            snprintf(buf, len, "failed, %d restart(s)%s", restarts, last);
            break;
        case SERVICE_INACTIVE:
        default:
            snprintf(buf, len, "inactive (dead), %d restart(s)%s", restarts, last);
            break;
    }

    return 0;
}

int service_manager_reload(Unit *unit) {
    ServiceEntry *entry = find_entry(unit);
    if (!entry || entry->pid <= 0)
        return 1;
    if (unit->exec_reload.count == 0)
        return 2;

    ExecContext ctx = { .main_pid = entry->pid };
    if (exec_run_list(unit, &unit->exec_reload, "ExecReload", start_timeout_sec(unit), 1, &ctx) != 0)
        return -1;
    return 0;
}

static Unit *known_units = NULL;
static size_t known_count = 0;

void service_manager_set_units(Unit *units, size_t count) {
    known_units = units;
    known_count = count;
}

static int entry_running(Unit *unit) {
    ServiceEntry *e = find_entry(unit);
    return e && e->pid > 0;
}

int service_manager_start_units(Unit *const *roots, size_t nroots) {
    size_t n = 0;
    DependencyItem *plan = dependency_start_plan(known_units, known_count, roots, nroots, &n);
    if (!plan)
        return nroots == 0 ? 0 : -1;       /* nothing to start, or out of memory (already logged) */

    unsigned char *failed = calloc(n ? n : 1, 1);
    if (!failed) {
        fprintf(stderr, "[service_manager] Out of memory while starting units\n");
        free(plan);
        return -1;
    }

    int any_failed = 0;

    for (size_t i = 0; i < n; i++) {
        Unit *u = plan[i].unit;
        const char *name = unit_name_or_unknown(u);

        if (plan[i].broken) {
            fprintf(stderr, "[service_manager] Not starting %s: %s\n", name, plan[i].reason);
            failed[i] = any_failed = 1;
            continue;
        }

        /* A Requires= dependency that failed to start fails this unit as well. */
        size_t cursor = 0;
        char dep_name[UNIT_VALUE_LEN];
        int dep_failed = 0;
        while (!dep_failed && dependency_next_name(&u->requires, &cursor, dep_name, sizeof(dep_name))) {
            Unit *dep = dependency_find(known_units, known_count, dep_name);
            for (size_t k = 0; dep && k < i; k++)
                if (plan[k].unit == dep && failed[k]) {
                    fprintf(stderr, "[service_manager] Not starting %s: required unit %s failed to start\n",
                            name, dep_name);
                    dep_failed = 1;
                }
        }
        if (dep_failed) {
            failed[i] = any_failed = 1;
            continue;
        }

        if (entry_running(u))
            continue;
        if (service_manager_start(u) != 0)
            failed[i] = any_failed = 1;
    }

    free(failed);
    free(plan);
    return any_failed ? -1 : 0;
}

int service_manager_start_unit(Unit *unit) {
    if (!unit)
        return -1;
    if (!known_units) {            /* no registry (e.g. unit tests): plain start */
        return service_manager_start(unit);
    }

    Unit *root = unit;
    if (service_manager_start_units(&root, 1) == 0)
        return 0;

    /* A failing optional (Wants=) dependency must not fail the requested unit. */
    return entry_running(unit) ? 0 : -1;
}

/* Dependents of `unit` in start order (the caller frees *sorted_out). If ordering fails they are
 * returned in discovery order, so a stop/restart still reaches every one of them. */
static Unit **ordered_dependents(Unit *unit, size_t *n_out) {
    *n_out = 0;
    if (!known_units)
        return NULL;

    size_t n = 0;
    Unit **deps = dependency_dependents(known_units, known_count, unit, &n);
    if (!deps)
        return NULL;

    Unit **sorted = calloc(n, sizeof(*sorted));
    if (sorted && dependency_sort(deps, n, sorted, NULL) >= 0) {
        free(deps);
        *n_out = n;
        return sorted;
    }

    free(sorted);
    *n_out = n;
    return deps;
}

int service_manager_stop_unit(Unit *unit) {
    size_t n = 0;
    Unit **deps = ordered_dependents(unit, &n);

    /* Dependents go first, in reverse start order. */
    for (size_t i = n; i-- > 0;) {
        if (service_manager_stop(deps[i]) == 0)
            fprintf(stderr, "[service_manager] Stopping %s (depends on %s)\n",
                    unit_name_or_unknown(deps[i]), unit_name_or_unknown(unit));
    }
    free(deps);
    return service_manager_stop(unit);
}

int service_manager_restart_unit(Unit *unit) {
    size_t n = 0;
    Unit **deps = ordered_dependents(unit, &n);

    int rc = service_manager_restart(unit);
    for (size_t i = 0; i < n; i++) {
        if (!entry_running(deps[i]))
            continue;               /* only restart dependents that are up */
        fprintf(stderr, "[service_manager] Restarting %s (depends on %s)\n",
                unit_name_or_unknown(deps[i]), unit_name_or_unknown(unit));
        service_manager_restart(deps[i]);
    }
    free(deps);
    return rc;
}

/* Shutdown without ordering (used only when memory for the ordered path is unavailable). */
static void stop_all_unordered(void) {
    for (size_t i = 0; i < service_count; i++) {
        ServiceEntry *entry = &service_table[i];
        entry->stopping = 1;
        entry->restart_after_stop = 0;
        if (entry->pid > 0) {
            entry->state = SERVICE_STOPPING;
            signal_service(entry->unit, entry->pid, SIGTERM);
        }
    }
    sleep(1);
    for (size_t i = 0; i < service_count; i++)
        if (service_table[i].pid > 0)
            signal_service(service_table[i].unit, service_table[i].pid, SIGKILL);

    pid_t pid;
    int status;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        service_manager_reap_status(pid, status);
    fprintf(stderr, "[service_manager] All services stopped\n");
}

void service_manager_stop_all(void) {
    if (service_count == 0) {
        fprintf(stderr, "[service_manager] No services to stop\n");
        return;
    }

    fprintf(stderr, "[service_manager] Stopping %zu service(s)...\n", service_count);

    /* Reverse dependency order: stop the units that start last first, one level at a time.
     * Units in the same level are independent and stop in parallel. */
    size_t n = service_count;
    Unit **set = calloc(n, sizeof(*set));
    Unit **sorted = calloc(n, sizeof(*sorted));
    size_t *level = calloc(n, sizeof(*level));
    pid_t *pids = calloc(n, sizeof(*pids));
    Unit **in_level = calloc(n, sizeof(*in_level));
    size_t max_level = 0;

    if (!set || !sorted || !level || !pids || !in_level) {
        fprintf(stderr, "[service_manager] Out of memory while ordering shutdown; stopping everything at once\n");
        free(set); free(sorted); free(level); free(pids); free(in_level);
        stop_all_unordered();
        return;
    }

    for (size_t i = 0; i < n; i++)
        set[i] = service_table[i].unit;
    if (dependency_sort(set, n, sorted, level) < 0) {
        /* Could not order: fall back to a single level in table order. */
        for (size_t i = 0; i < n; i++) {
            sorted[i] = set[i];
            level[i] = 0;
        }
    }
    for (size_t i = 0; i < n; i++)
        if (level[i] > max_level) max_level = level[i];

    for (size_t l = max_level + 1; l-- > 0;) {
        size_t m = 0;
        int wait_ms = 1000;

        for (size_t i = 0; i < n; i++) {
            if (level[i] != l) continue;
            ServiceEntry *entry = find_entry(sorted[i]);
            if (!entry) continue;
            entry->stopping = 1;
            entry->restart_after_stop = 0;
            if (entry->pid <= 0) continue;
            entry->state = SERVICE_STOPPING;
            run_exec_stop(entry);
            fprintf(stderr, "[service_manager] Sending SIGTERM to %s (PID %d)\n",
                    unit_name_or_unknown(entry->unit), entry->pid);
            signal_service(entry->unit, entry->pid, SIGTERM);
            pids[m] = entry->pid;
            in_level[m++] = entry->unit;
            int t = parse_seconds_or_default(entry->unit->timeout_stop_sec,
                                             sizeof(entry->unit->timeout_stop_sec), 5) * 1000;
            if (t > wait_ms) wait_ms = t;
        }

        /* Wait for this level to exit (bounded by the longest TimeoutStopSec in it). */
        for (int waited = 0; m > 0 && waited <= wait_ms; waited += 20) {
            pid_t pid;
            int status;
            while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
                service_manager_reap_status(pid, status);
            int alive = 0;
            for (size_t i = 0; i < m; i++) {
                ServiceEntry *e = find_entry(in_level[i]);
                if (e && e->pid > 0) alive = 1;
            }
            if (!alive) break;
            usleep(20000);
        }

        /* Anything still alive, or left behind in the process group, gets SIGKILL. */
        for (size_t i = 0; i < m; i++) {
            ServiceEntry *entry = find_entry(in_level[i]);
            if (entry && entry->pid > 0) {
                fprintf(stderr, "[service_manager] Sending SIGKILL to %s (PID %d)\n",
                        unit_name_or_unknown(entry->unit), entry->pid);
                signal_service(entry->unit, entry->pid, SIGKILL);
            } else if (strcasecmp(in_level[i]->kill_mode, "process") != 0) {
                kill(-pids[i], SIGKILL);   /* stragglers of an exited wrapper; ESRCH is fine */
            }
        }

        pid_t pid;
        int status;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
            service_manager_reap_status(pid, status);
    }

    free(set);
    free(sorted);
    free(level);
    free(pids);
    free(in_level);
    fprintf(stderr, "[service_manager] All services stopped\n");
}
