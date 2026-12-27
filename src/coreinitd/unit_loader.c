#include "unit_loader.h"
#include "unit_verbs.h"
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>

static UnitType infer_unit_type(const char *filename) {
    if (!filename) return UNIT_UNKNOWN;
    if (strstr(filename, ".service")) return UNIT_SERVICE;
    if (strstr(filename, ".socket"))  return UNIT_SOCKET;
    if (strstr(filename, ".timer"))   return UNIT_TIMER;
    if (strstr(filename, ".target"))  return UNIT_TARGET;
    return UNIT_UNKNOWN;
}

static char *trim(char *s) {
    if (!s) return NULL;

    while (isspace((unsigned char)*s)) s++;

    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)*(end - 1))) end--;
    *end = '\0';

    return s;
}

/* Where the line being parsed came from, so truncation warnings can point at it. */
static const char *current_path = NULL;
static int current_line = 0;

static void copy_value(char *dst, size_t dst_len, const char *val) {
    if (!dst || dst_len == 0) return;
    if (!val) val = "";

    size_t len = strlen(val);
    if (len >= dst_len) {
        /* A silently shortened ExecStart= would run a different command, so always say so. */
        fprintf(stderr, "[unit_loader] WARNING %s:%d: value is %zu bytes, longer than the %zu-byte limit; truncated\n",
                current_path ? current_path : "?", current_line, len, dst_len - 1);
        len = dst_len - 1;
    }
    memcpy(dst, val, len);
    dst[len] = '\0';
}

static void append_value(UnitStringList *list, const char *val) {
    if (!list || !val) return;
    if (list->count >= UNIT_LIST_MAX) return;

    copy_value(list->values[list->count], sizeof(list->values[list->count]), val);
    list->count++;
}

static int parse_bool(const char *val) {
    if (!val) return 0;

    return strcasecmp(val, "yes") == 0 ||
           strcasecmp(val, "true") == 0 ||
           strcasecmp(val, "on") == 0 ||
           strcmp(val, "1") == 0;
}

static UnitSection parse_section(const char *line) {
    if (!line) return UNIT_SECTION_UNKNOWN;
    if (strcasecmp(line, "[Unit]") == 0) return UNIT_SECTION_UNIT;
    if (strcasecmp(line, "[Service]") == 0) return UNIT_SECTION_SERVICE;
    if (strcasecmp(line, "[Socket]") == 0) return UNIT_SECTION_SOCKET;
    if (strcasecmp(line, "[Install]") == 0) return UNIT_SECTION_INSTALL;
    if (strcasecmp(line, "[Timer]") == 0) return UNIT_SECTION_TIMER;
    return UNIT_SECTION_UNKNOWN;
}

static void parse_unit_verb(Unit *out, const char *key, const char *val) {
    if (!out || !key || !val) return;

    if (strcasecmp(key, "After") == 0)
        append_value(&out->after, val);
    else if (strcasecmp(key, "Description") == 0)
        copy_value(out->description, sizeof(out->description), val);
    else if (strcasecmp(key, "Documentation") == 0)
        append_value(&out->documentation, val);
    else if (strcasecmp(key, "PartOf") == 0)
        append_value(&out->part_of, val);
    else if (strcasecmp(key, "Requires") == 0)
        append_value(&out->requires, val);
    else if (strcasecmp(key, "Wants") == 0)
        append_value(&out->wants, val);
    else if (strcasecmp(key, "Before") == 0)
        append_value(&out->before, val);
    else if (strcasecmp(key, "StartLimitBurst") == 0)
        out->start_limit_burst = atoi(val);
    else if (strcasecmp(key, "StartLimitIntervalSec") == 0)
        copy_value(out->start_limit_interval_sec, sizeof(out->start_limit_interval_sec), val);
    else if (strcasecmp(key, "BindsTo") == 0) {
        append_value(&out->binds_to, val);
        append_value(&out->requires, val);      /* BindsTo= is a stronger Requires= */
    }
    else if (strcasecmp(key, "Requisite") == 0)
        append_value(&out->requisite, val);
    else if (strcasecmp(key, "Conflicts") == 0)
        append_value(&out->conflicts, val);
    else if (strcasecmp(key, "OnFailure") == 0)
        append_value(&out->on_failure, val);
    else if (strcasecmp(key, "StopWhenUnneeded") == 0)
        out->stop_when_unneeded = parse_bool(val);
    else if (strcasecmp(key, "RefuseManualStart") == 0)
        out->refuse_manual_start = parse_bool(val);
    else if (strcasecmp(key, "RefuseManualStop") == 0)
        out->refuse_manual_stop = parse_bool(val);
    else if (strcasecmp(key, "JobTimeoutSec") == 0)
        copy_value(out->job_timeout_sec, sizeof(out->job_timeout_sec), val);
    else if (strcasecmp(key, "StartLimitAction") == 0)
        copy_value(out->start_limit_action, sizeof(out->start_limit_action), val);
    else if (strncasecmp(key, "Condition", 9) == 0 && key[9]) {
        char entry[UNIT_VALUE_LEN];
        snprintf(entry, sizeof(entry), "%s=%s", key + 9, val);
        append_value(&out->conditions, entry);
    }
    else if (strncasecmp(key, "Assert", 6) == 0 && key[6]) {
        char entry[UNIT_VALUE_LEN];
        snprintf(entry, sizeof(entry), "%s=%s", key + 6, val);
        append_value(&out->asserts, entry);
    }
}

static const char *const unit_directory_kinds[5] = {
    "Runtime", "State", "Cache", "Logs", "Configuration"
};

/* RuntimeDirectory= ... ConfigurationDirectory= and their *DirectoryMode= settings. */
static int parse_directory_verb(Unit *out, const char *key, const char *val) {
    for (int k = 0; k < 5; k++) {
        size_t n = strlen(unit_directory_kinds[k]);
        if (strncasecmp(key, unit_directory_kinds[k], n) != 0 || strncasecmp(key + n, "Directory", 9) != 0)
            continue;
        const char *rest = key + n + 9;
        if (*rest == '\0') {
            size_t used = strlen(out->directories[k]);
            snprintf(out->directories[k] + used, sizeof(out->directories[k]) - used, "%s%s", used ? " " : "", val);
            return 1;
        }
        if (strcasecmp(rest, "Mode") == 0) {
            copy_value(out->directory_modes[k], sizeof(out->directory_modes[k]), val);
            return 1;
        }
    }
    return 0;
}

static void parse_service_verb(Unit *out, const char *key, const char *val) {
    if (!out || !key || !val) return;

    if (strcasecmp(key, "AmbientCapabilities") == 0)
        append_value(&out->ambient_capabilities, val);
    else if (strcasecmp(key, "BusName") == 0)
        copy_value(out->bus_name, sizeof(out->bus_name), val);
    else if (strcasecmp(key, "Environment") == 0)
        append_value(&out->environment, val);
    else if (strcasecmp(key, "EnvironmentFile") == 0)
        append_value(&out->environment_file, val);
    else if (strcasecmp(key, "ExecCondition") == 0)
        append_value(&out->exec_condition, val);
    else if (strcasecmp(key, "User") == 0)
        copy_value(out->user, sizeof(out->user), val);
    else if (strcasecmp(key, "Group") == 0)
        copy_value(out->group, sizeof(out->group), val);
    else if (strcasecmp(key, "SupplementaryGroups") == 0) {
        size_t used = strlen(out->supplementary_groups);          /* repeated lines accumulate */
        snprintf(out->supplementary_groups + used, sizeof(out->supplementary_groups) - used, "%s%s", used ? " " : "", val);
    }
    else if (strcasecmp(key, "WorkingDirectory") == 0)
        copy_value(out->working_directory, sizeof(out->working_directory), val);
    else if (strcasecmp(key, "RootDirectory") == 0)
        copy_value(out->root_directory, sizeof(out->root_directory), val);
    else if (strcasecmp(key, "UMask") == 0)
        copy_value(out->umask_value, sizeof(out->umask_value), val);
    else if (strcasecmp(key, "Nice") == 0)
        copy_value(out->nice_value, sizeof(out->nice_value), val);
    else if (strcasecmp(key, "OOMScoreAdjust") == 0)
        copy_value(out->oom_score_adjust, sizeof(out->oom_score_adjust), val);
    else if (strcasecmp(key, "LimitNOFILE") == 0)
        copy_value(out->limit_nofile, sizeof(out->limit_nofile), val);
    else if (strcasecmp(key, "LimitCORE") == 0)
        copy_value(out->limit_core, sizeof(out->limit_core), val);
    else if (strcasecmp(key, "LimitNPROC") == 0)
        copy_value(out->limit_nproc, sizeof(out->limit_nproc), val);
    else if (strcasecmp(key, "RuntimeDirectoryPreserve") == 0)
        copy_value(out->runtime_directory_preserve, sizeof(out->runtime_directory_preserve), val);
    else if (parse_directory_verb(out, key, val))
        ;
    else if (strcasecmp(key, "ExecReload") == 0)
        append_value(&out->exec_reload, val);
    else if (strcasecmp(key, "ExecStartPre") == 0)
        append_value(&out->exec_start_pre, val);
    else if (strcasecmp(key, "ExecStop") == 0)
        append_value(&out->exec_stop, val);
    else if (strcasecmp(key, "ExecStopPost") == 0)
        append_value(&out->exec_stop_post, val);
    else if (strcasecmp(key, "TimeoutSec") == 0) {
        copy_value(out->timeout_start_sec, sizeof(out->timeout_start_sec), val);
        copy_value(out->timeout_stop_sec, sizeof(out->timeout_stop_sec), val);
    } else if (strcasecmp(key, "TimeoutStartSec") == 0)
        copy_value(out->timeout_start_sec, sizeof(out->timeout_start_sec), val);
    else if (strcasecmp(key, "ExecStart") == 0)
        copy_value(out->exec_start, sizeof(out->exec_start), val);
    else if (strcasecmp(key, "ExecStartPost") == 0)
        append_value(&out->exec_start_post, val);
    else if (strcasecmp(key, "StandardInput") == 0)
        copy_value(out->standard_input, sizeof(out->standard_input), val);
    else if (strcasecmp(key, "StandardOutput") == 0)
        copy_value(out->standard_output, sizeof(out->standard_output), val);
    else if (strcasecmp(key, "StandardError") == 0)
        copy_value(out->standard_error, sizeof(out->standard_error), val);
    else if (strcasecmp(key, "KillMode") == 0)
        copy_value(out->kill_mode, sizeof(out->kill_mode), val);
    else if (strcasecmp(key, "MemoryDenyWriteExecute") == 0) {
        out->memory_deny_write_execute = parse_bool(val);
        out->memory_deny_write_execute_set = 1;
    } else if (strcasecmp(key, "NoNewPrivileges") == 0) {
        out->no_new_privileges = parse_bool(val);
        out->no_new_privileges_set = 1;
    }
    else if (strcasecmp(key, "MemoryMax") == 0)
        copy_value(out->memory_max, sizeof(out->memory_max), val);
    else if (strcasecmp(key, "MemoryHigh") == 0)
        copy_value(out->memory_high, sizeof(out->memory_high), val);
    else if (strcasecmp(key, "CPUQuota") == 0)
        copy_value(out->cpu_quota, sizeof(out->cpu_quota), val);
    else if (strcasecmp(key, "CPUWeight") == 0)
        copy_value(out->cpu_weight, sizeof(out->cpu_weight), val);
    else if (strcasecmp(key, "TasksMax") == 0)
        copy_value(out->tasks_max, sizeof(out->tasks_max), val);
    else if (strcasecmp(key, "WatchdogSec") == 0)
        copy_value(out->watchdog_sec, sizeof(out->watchdog_sec), val);
    else if (strcasecmp(key, "SyslogIdentifier") == 0)
        copy_value(out->syslog_identifier, sizeof(out->syslog_identifier), val);
    else if (strcasecmp(key, "SyslogLevel") == 0)
        copy_value(out->syslog_level, sizeof(out->syslog_level), val);
    else if (strcasecmp(key, "SyslogFacility") == 0)
        copy_value(out->syslog_facility, sizeof(out->syslog_facility), val);
    else if (strcasecmp(key, "LogLevelMax") == 0)
        copy_value(out->log_level_max, sizeof(out->log_level_max), val);
    else if (strcasecmp(key, "SyslogLevelPrefix") == 0)
        out->syslog_level_prefix_no = !parse_bool(val);
    else if (strcasecmp(key, "TTYPath") == 0)
        copy_value(out->tty_path, sizeof(out->tty_path), val);
    else if (strcasecmp(key, "StandardInputText") == 0) {
        if (!*val) {
            out->standard_input_text.count = 0;
        } else {
            char un[UNIT_VALUE_LEN];
            size_t w = 0;
            for (const char *r = val; *r && w + 2 < sizeof(un); r++) {
                if (*r == '\\' && r[1]) {
                    r++;
                    un[w++] = *r == 'n' ? '\n' : *r == 't' ? '\t' : *r;
                } else
                    un[w++] = *r;
            }
            un[w++] = '\n';                               /* every assignment is a line */
            un[w] = '\0';
            append_value(&out->standard_input_text, un);
        }
    }
    else if (strcasecmp(key, "StandardInputData") == 0) {
        if (!*val)
            out->standard_input_data.count = 0;
        else
            append_value(&out->standard_input_data, val);
    }
    else if (strcasecmp(key, "PrivateTmp") == 0)
        out->private_tmp = parse_bool(val);
    else if (strcasecmp(key, "PrivateDevices") == 0)
        out->private_devices = parse_bool(val);
    else if (strcasecmp(key, "PrivateNetwork") == 0)
        out->private_network = parse_bool(val);
    else if (strcasecmp(key, "ProtectKernelTunables") == 0)
        out->protect_kernel_tunables = parse_bool(val);
    else if (strcasecmp(key, "ProtectControlGroups") == 0)
        out->protect_control_groups = parse_bool(val);
    else if (strcasecmp(key, "ProtectSystem") == 0)
        copy_value(out->protect_system, sizeof(out->protect_system), val);
    else if (strcasecmp(key, "ProtectHome") == 0)
        copy_value(out->protect_home, sizeof(out->protect_home), val);
    else if (strcasecmp(key, "ReadWritePaths") == 0 || strcasecmp(key, "ReadOnlyPaths") == 0 ||
             strcasecmp(key, "InaccessiblePaths") == 0) {
        UnitStringList *l = strcasecmp(key, "ReadWritePaths") == 0 ? &out->read_write_paths
                          : strcasecmp(key, "ReadOnlyPaths") == 0 ? &out->read_only_paths
                          : &out->inaccessible_paths;
        if (!*val)
            l->count = 0;
        char tmp[UNIT_VALUE_LEN];
        copy_value(tmp, sizeof(tmp), val);
        for (char *save, *w = strtok_r(tmp, " \t", &save); w; w = strtok_r(NULL, " \t", &save))
            append_value(l, w);
    }
    else if (strcasecmp(key, "CapabilityBoundingSet") == 0) {
        out->capability_bounding_set_assigned = 1;
        if (!*val)
            out->capability_bounding_set.count = 0;     /* an empty assignment: no capabilities at all */
        char tmp[UNIT_VALUE_LEN];
        copy_value(tmp, sizeof(tmp), val);
        for (char *save, *w = strtok_r(tmp, " \t", &save); w; w = strtok_r(NULL, " \t", &save))
            append_value(&out->capability_bounding_set, w);
    }
    else if (strcasecmp(key, "Restart") == 0)
        copy_value(out->restart, sizeof(out->restart), val);
    else if (strcasecmp(key, "RestartForceExitStatus") == 0)
        append_value(&out->restart_force_exit_status, val);
    else if (strcasecmp(key, "RestartSec") == 0)
        copy_value(out->restart_sec, sizeof(out->restart_sec), val);
    else if (strcasecmp(key, "Service") == 0)
        copy_value(out->service, sizeof(out->service), val);
    else if (strcasecmp(key, "Slice") == 0)
        copy_value(out->slice, sizeof(out->slice), val);
    else if (strcasecmp(key, "Socket") == 0)
        copy_value(out->socket_unit, sizeof(out->socket_unit), val);
    else if (strcasecmp(key, "RestartPreventExitStatus") == 0)
        append_value(&out->restart_prevent_exit_status, val);
    else if (strcasecmp(key, "SendSIGKILL") == 0)
        copy_value(out->send_sigkill, sizeof(out->send_sigkill), val);
    else if (strcasecmp(key, "SuccessExitStatus") == 0)
        append_value(&out->success_exit_status, val);
    else if (strcasecmp(key, "SystemCallArchitectures") == 0)
        copy_value(out->system_call_architectures, sizeof(out->system_call_architectures), val);
    else if (strcasecmp(key, "TimeoutStopSec") == 0)
        copy_value(out->timeout_stop_sec, sizeof(out->timeout_stop_sec), val);
    else if (strcasecmp(key, "Type") == 0)
        copy_value(out->type_name, sizeof(out->type_name), val);
    else if (strcasecmp(key, "RemainAfterExit") == 0)
        out->remain_after_exit = parse_bool(val);
    else if (strcasecmp(key, "PIDFile") == 0)
        copy_value(out->pid_file, sizeof(out->pid_file), val);
    else if (strcasecmp(key, "NotifyAccess") == 0)
        copy_value(out->notify_access, sizeof(out->notify_access), val);
    else if (strcasecmp(key, "Sandbox") == 0) {
        out->sandbox = parse_bool(val);
        out->sandbox_set = 1;
    }
}

/* Listen*= values keep their order and kind; an empty assignment resets the list. */
static void append_listen(Unit *out, char kind, const char *val) {
    if (!*val) {
        out->listens.count = 0;
        return;
    }
    char tagged[UNIT_VALUE_LEN];
    snprintf(tagged, sizeof(tagged), "%c:%s", kind, val);
    append_value(&out->listens, tagged);
}

static void parse_socket_verb(Unit *out, const char *key, const char *val) {
    if (!out || !key || !val) return;

    if (strcasecmp(key, "Accept") == 0) {
        out->accept = parse_bool(val);
        out->accept_set = 1;
    }
    else if (strcasecmp(key, "DirectoryMode") == 0)
        copy_value(out->directory_mode, sizeof(out->directory_mode), val);
    else if (strcasecmp(key, "ExecStartPre") == 0)
        append_value(&out->exec_start_pre, val);
    else if (strcasecmp(key, "ExecStartPost") == 0)
        append_value(&out->exec_start_post, val);
    else if (strcasecmp(key, "ExecStopPost") == 0)
        append_value(&out->exec_stop_post, val);
    else if (strcasecmp(key, "MaxConnections") == 0) {
        char *end;
        long v = strtol(val, &end, 10);
        out->max_connections = (*val && *end == '\0' && v > 0 && v < 100000) ? (int)v : 0;
    }
    else if (strcasecmp(key, "FileDescriptorName") == 0)
        copy_value(out->file_descriptor_name, sizeof(out->file_descriptor_name), val);
    else if (strcasecmp(key, "ListenStream") == 0) {
        copy_value(out->listen_stream, sizeof(out->listen_stream), val);
        append_listen(out, 'S', val);
    }
    else if (strcasecmp(key, "ListenDatagram") == 0)
        append_listen(out, 'D', val);
    else if (strcasecmp(key, "ListenSequentialPacket") == 0)
        append_listen(out, 'Q', val);
    else if (strcasecmp(key, "ListenFIFO") == 0)
        append_listen(out, 'F', val);
    else if (strcasecmp(key, "ListenNetlink") == 0)
        append_listen(out, 'N', val);
    else if (strcasecmp(key, "Backlog") == 0) {
        char *end;
        long v = strtol(val, &end, 10);
        out->backlog = (*val && *end == '\0' && v > 0 && v < 1000000) ? (int)v : 0;
    }
    else if (strcasecmp(key, "MaxConnectionsPerSource") == 0) {
        char *end;
        long v = strtol(val, &end, 10);
        out->max_connections_per_source = (*val && *end == '\0' && v > 0 && v < 100000) ? (int)v : 0;
    }
    else if (strcasecmp(key, "KeepAlive") == 0)
        out->keep_alive = parse_bool(val);
    else if (strcasecmp(key, "NoDelay") == 0)
        out->no_delay = parse_bool(val);
    else if (strcasecmp(key, "ReusePort") == 0)
        out->reuse_port = parse_bool(val);
    else if (strcasecmp(key, "FreeBind") == 0)
        out->free_bind = parse_bool(val);
    else if (strcasecmp(key, "Transparent") == 0)
        out->transparent = parse_bool(val);
    else if (strcasecmp(key, "PassCredentials") == 0)
        out->pass_credentials = parse_bool(val);
    else if (strcasecmp(key, "RemoveOnStop") == 0)
        out->remove_on_stop = parse_bool(val);
    else if (strcasecmp(key, "BindIPv6Only") == 0)
        copy_value(out->bind_ipv6_only, sizeof(out->bind_ipv6_only), val);
    else if (strcasecmp(key, "SocketUser") == 0)
        copy_value(out->socket_user, sizeof(out->socket_user), val);
    else if (strcasecmp(key, "SocketGroup") == 0)
        copy_value(out->socket_group, sizeof(out->socket_group), val);
    else if (strcasecmp(key, "Symlinks") == 0) {
        /* space separated list of paths; an empty assignment resets it */
        if (!*val)
            out->symlinks.count = 0;
        char tmp[UNIT_VALUE_LEN];
        copy_value(tmp, sizeof(tmp), val);
        for (char *save, *w = strtok_r(tmp, " \t", &save); w; w = strtok_r(NULL, " \t", &save))
            append_value(&out->symlinks, w);
    }
    else if (strcasecmp(key, "Service") == 0)
        copy_value(out->service, sizeof(out->service), val);
    else if (strcasecmp(key, "SocketMode") == 0)
        copy_value(out->socket_mode, sizeof(out->socket_mode), val);
}

static void parse_install_verb(Unit *out, const char *key, const char *val) {
    if (!out || !key || !val) return;

    if (strcasecmp(key, "WantedBy") == 0)
        append_value(&out->wanted_by, val);
    else if (strcasecmp(key, "RequiredBy") == 0)
        append_value(&out->required_by, val);
}

int unit_add_dependency(Unit *unit, int strong, const char *name) {
    if (!unit || !name || !*name)
        return -1;
    UnitStringList *list = strong ? &unit->requires : &unit->wants;
    if (list->count >= UNIT_LIST_MAX)
        return -1;
    append_value(list, name);
    return 0;
}

static void parse_timer_verb(Unit *out, const char *key, const char *val) {
    if (!out || !key || !val) return;

    static const struct { const char *key; size_t off; } lists[] = {
        { "OnCalendar", offsetof(Unit, on_calendar) }, { "OnActiveSec", offsetof(Unit, on_active) },
        { "OnBootSec", offsetof(Unit, on_boot) }, { "OnStartupSec", offsetof(Unit, on_startup) },
        { "OnUnitActiveSec", offsetof(Unit, on_unit_active) },
        { "OnUnitInactiveSec", offsetof(Unit, on_unit_inactive) },
    };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        if (strcasecmp(key, lists[i].key) != 0)
            continue;
        UnitStringList *l = (UnitStringList *)((char *)out + lists[i].off);
        if (!*val)
            l->count = 0;                    /* an empty assignment resets the list */
        else
            append_value(l, val);
        break;
    }

    if (strcasecmp(key, "OnBootSec") == 0)
        copy_value(out->on_boot_sec, sizeof(out->on_boot_sec), val);
    else if (strcasecmp(key, "OnUnitActiveSec") == 0)
        copy_value(out->on_active_sec, sizeof(out->on_active_sec), val);
    else if (strcasecmp(key, "Persistent") == 0)
        out->persistent = parse_bool(val);
    else if (strcasecmp(key, "RemainAfterElapse") == 0)
        out->remain_after_elapse_no = !parse_bool(val);
    else if (strcasecmp(key, "WakeSystem") == 0)
        out->wake_system = parse_bool(val);
    else if (strcasecmp(key, "FixedRandomDelay") == 0)
        out->fixed_random_delay = parse_bool(val);
    else if (strcasecmp(key, "AccuracySec") == 0)
        copy_value(out->accuracy_sec, sizeof(out->accuracy_sec), val);
    else if (strcasecmp(key, "RandomizedDelaySec") == 0)
        copy_value(out->randomized_delay_sec, sizeof(out->randomized_delay_sec), val);
    else if (strcasecmp(key, "Unit") == 0)
        copy_value(out->timer_unit, sizeof(out->timer_unit), val);
}

static void parse_verb(Unit *out, UnitSection section, const char *key, const char *val) {
    if (!out || !key || !val) return;

    switch (section) {
        case UNIT_SECTION_UNIT:
            parse_unit_verb(out, key, val);
            break;
        case UNIT_SECTION_SERVICE:
            parse_service_verb(out, key, val);
            break;
        case UNIT_SECTION_SOCKET:
            parse_socket_verb(out, key, val);
            break;
        case UNIT_SECTION_INSTALL:
            parse_install_verb(out, key, val);
            break;
        case UNIT_SECTION_TIMER:
            parse_timer_verb(out, key, val);
            break;
        case UNIT_SECTION_NONE:
        case UNIT_SECTION_UNKNOWN:
            // Backward-compatible fallback for existing simple fixture files.
            parse_unit_verb(out, key, val);
            parse_service_verb(out, key, val);
            parse_socket_verb(out, key, val);
            parse_install_verb(out, key, val);
            parse_timer_verb(out, key, val);
            break;
    }
}

typedef enum {
    LINE_OK,
    LINE_EOF,        /* nothing left to read */
    LINE_TOO_LONG,   /* did not fit; the rest of the line was consumed and dropped */
    LINE_INVALID,    /* contains a NUL byte */
    LINE_IO_ERROR
} LineStatus;

/*
 * Read one physical line into buf (capacity cap >= 1), without the line ending.
 * Never writes past buf[cap - 1]; buf is always NUL terminated. *len is the stored
 * length and *continues says whether the line ended in a backslash (also when the
 * line was too long to store, so continuation lines can still be skipped as a unit).
 */
static LineStatus read_physical_line(FILE *f, char *buf, size_t cap, size_t *len, int *continues) {
    size_t n = 0;
    int too_long = 0, has_nul = 0, saw_any = 0, last = 0, c;

    *len = 0;
    *continues = 0;
    if (cap == 0)
        return LINE_IO_ERROR;
    buf[0] = '\0';

    while ((c = fgetc(f)) != EOF) {
        saw_any = 1;
        if (c == '\n')
            break;
        if (c == '\0')
            has_nul = 1;
        last = c;
        if (n + 1 < cap)
            buf[n++] = (char)c;
        else
            too_long = 1;
    }

    if (c == EOF && ferror(f))
        return LINE_IO_ERROR;
    if (c == EOF && !saw_any)
        return LINE_EOF;

    /* Tolerate CRLF files. */
    if (!too_long && n > 0 && buf[n - 1] == '\r') {
        n--;
        last = n > 0 ? (unsigned char)buf[n - 1] : 0;
    }
    buf[n] = '\0';
    *len = n;
    *continues = (last == '\\');

    if (has_nul)
        return LINE_INVALID;
    return too_long ? LINE_TOO_LONG : LINE_OK;
}

/*
 * Read one logical line: physical lines ending in a backslash are joined with a single
 * space, as in systemd. *lineno is advanced past every physical line consumed and
 * *first_lineno is set to the number of the first one. On any status other than LINE_OK
 * the whole logical line (including its continuations) has been consumed and dropped.
 */
static LineStatus read_logical_line(FILE *f, char *line, size_t cap, int *lineno, int *first_lineno) {
    char piece[UNIT_LINE_MAX];
    size_t len = 0;
    LineStatus result = LINE_OK;
    int joined = 0, continues;

    line[0] = '\0';
    *first_lineno = *lineno + 1;

    do {
        size_t plen;
        LineStatus st = read_physical_line(f, piece, sizeof(piece), &plen, &continues);

        if (st == LINE_IO_ERROR)
            return st;
        if (st == LINE_EOF)           /* also covers a dangling backslash at end of file */
            return joined ? result : LINE_EOF;
        (*lineno)++;

        if (st != LINE_OK) {
            if (result == LINE_OK)
                result = st;
        } else if (result == LINE_OK) {
            char *text = piece;
            if (continues && plen > 0)
                piece[--plen] = '\0';  /* drop the backslash */
            while (plen > 0 && isspace((unsigned char)piece[plen - 1]))
                piece[--plen] = '\0';
            if (joined)
                while (isspace((unsigned char)*text))
                    text++;
            size_t tlen = strlen(text);
            size_t need = tlen + (joined && len > 0 ? 1 : 0);

            if (need >= cap - len) {
                result = LINE_TOO_LONG;
            } else {
                if (joined && len > 0)
                    line[len++] = ' ';
                memcpy(line + len, text, tlen);
                len += tlen;
                line[len] = '\0';
            }
        }
        joined = 1;
    } while (continues);

    return result;
}

int load_unit(const char *path, Unit *out) {
    if (!path || !out) return -1;

    memset(out, 0, sizeof(Unit));

    FILE *f = fopen(path, "r");
    if (!f) return -1;

    out->type = infer_unit_type(path);
    copy_value(out->name, sizeof(out->name), path);

    UnitSection section = UNIT_SECTION_NONE;
    char line[UNIT_LINE_MAX];
    int lineno = 0;
    int rc = 0;
    current_path = path;

    for (;;) {
        int first_line;
        LineStatus st = read_logical_line(f, line, sizeof(line), &lineno, &first_line);
        current_line = first_line;

        if (st == LINE_EOF)
            break;
        if (st == LINE_IO_ERROR) {
            fprintf(stderr, "[unit_loader] ERROR %s:%d: read error: %s\n", path, first_line, strerror(errno));
            rc = -1;
            break;
        }
        if (st == LINE_TOO_LONG) {
            fprintf(stderr, "[unit_loader] WARNING %s:%d: line longer than %d bytes; ignored\n",
                    path, first_line, UNIT_LINE_MAX - 1);
            continue;
        }
        if (st == LINE_INVALID) {
            fprintf(stderr, "[unit_loader] WARNING %s:%d: line contains a NUL byte; ignored\n", path, first_line);
            continue;
        }

        char *trimmed = trim(line);

        if (trimmed[0] == '\0' || trimmed[0] == '#' || trimmed[0] == ';') continue;

        if (trimmed[0] == '[') {
            section = parse_section(trimmed);
            out->last_section = section;
            if (section == UNIT_SECTION_UNKNOWN && coreinitd_verbose())
                fprintf(stderr, "[unit_loader] WARNING %s:%d: unknown section %s; its keys are not handled\n",
                        path, first_line, trimmed);
            continue;
        }

        char *eq = strchr(trimmed, '=');
        if (!eq) continue;

        *eq = 0;
        char *key = trim(trimmed);
        char *val = trim(eq + 1);

        if (coreinitd_verbose() || (section == UNIT_SECTION_SERVICE && unit_verb_is_security(key))) {
            char note[320];
            if (unit_verb_classify(section, key, note, sizeof(note)) != VERB_CLASS_OK) {
                int known = section != UNIT_SECTION_NONE && section != UNIT_SECTION_UNKNOWN;
                fprintf(stderr, "[unit_loader] WARNING %s:%d: %s%s%s%s= %s%s\n",
                        path, first_line, known ? "[" : "", known ? unit_section_name(section) : "",
                        known ? "] " : "", key, note,
                        unit_verb_is_security(key) ? " (the service runs WITHOUT this restriction)" : "");
            }
        }

        parse_verb(out, section, key, val);
    }

    current_path = NULL;
    current_line = 0;
    if (fclose(f) != 0 && rc == 0) {
        fprintf(stderr, "[unit_loader] ERROR %s: close failed: %s\n", path, strerror(errno));
        rc = -1;
    }
    return rc;
}
