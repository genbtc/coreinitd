#include "unit_verbs.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static int verbose_enabled = 0;

void coreinitd_set_verbose(int on) { verbose_enabled = on ? 1 : 0; }
int coreinitd_verbose(void) { return verbose_enabled; }

typedef struct {
    UnitSection section;
    const char *key;
    VerbStatus status;
    const char *note;   /* limits for IMPLEMENTED, the TODO for the others */
} VerbInfo;

#define SEC_UNIT    UNIT_SECTION_UNIT
#define SEC_SERVICE UNIT_SECTION_SERVICE
#define SEC_SOCKET  UNIT_SECTION_SOCKET
#define SEC_TIMER   UNIT_SECTION_TIMER
#define SEC_INSTALL UNIT_SECTION_INSTALL

#define IMPL(sec, key, note)  { sec, key, VERB_IMPLEMENTED, note }
#define PARSED(sec, key, note) { sec, key, VERB_PARSED_ONLY, note }
#define TODO(sec, key, note)  { sec, key, VERB_UNIMPLEMENTED, note }

/*
 * Keep this list honest: IMPLEMENTED means the runtime really acts on the
 * value. Entries are grouped by section; within a group the order is
 * implemented, parsed-only, then not-yet-parsed.
 */
static const VerbInfo verbs[] = {
    /* ---- [Unit] ---- */
    IMPL(SEC_UNIT, "Description", "informational"),
    IMPL(SEC_UNIT, "Documentation", "informational"),
    IMPL(SEC_UNIT, "StartLimitBurst", "max starts within StartLimitIntervalSec (default 10s)"),
    IMPL(SEC_UNIT, "After", "start order of services (spawn order; Type=simple has no readiness) and reverse stop order"),
    IMPL(SEC_UNIT, "Before", "same as After= with the units swapped"),
    IMPL(SEC_UNIT, "Requires", "pulled in on start; a missing/failed Requires= fails the unit; stop/restart propagates to dependents; unknown targets are ignored, built-in/loaded .target units are started"),
    IMPL(SEC_UNIT, "Wants", "pulled in on start; missing or failing units are only a warning; unknown targets are ignored"),
    IMPL(SEC_UNIT, "PartOf", "stop/restart of the named service propagates to this one"),
    IMPL(SEC_UNIT, "StartLimitIntervalSec", "sliding window for StartLimitBurst; 0 disables the limit"),
    IMPL(SEC_UNIT, "BindsTo", "like Requires=, and this unit is stopped when the bound unit stops or fails"),
    IMPL(SEC_UNIT, "Requisite", "start fails unless the other unit is already active (it is not pulled in)"),
    IMPL(SEC_UNIT, "Conflicts", "starting this unit stops the conflicting units (either direction)"),
    IMPL(SEC_UNIT, "OnFailure", "start these units when this one ends up failed"),
    TODO(SEC_UNIT, "DefaultDependencies", "TODO: implicit ordering; coreinitd adds none"),
    IMPL(SEC_UNIT, "StopWhenUnneeded", "stopped once no running unit needs it any more (only after a dependent has gone)"),
    IMPL(SEC_UNIT, "RefuseManualStop", "stop/restart requests from the control socket are refused"),
    IMPL(SEC_UNIT, "RefuseManualStart", "start/restart requests from the control socket are refused; dependencies and boot still work"),
    IMPL(SEC_UNIT, "JobTimeoutSec", "a start job still pending after this long is failed (the unit is not killed)"),
    IMPL(SEC_UNIT, "StartLimitAction", "exit/exit-force stop coreinitd; reboot/poweroff are ignored (not PID 1)"),
    IMPL(SEC_UNIT, "Condition*", "skips the start when false; supports | and !; see condition.c for the implemented checks (unknown ones are assumed true)"),
    IMPL(SEC_UNIT, "Assert*", "fails the start when false (no restart); same checks as Condition*"),

    /* ---- [Service] ---- */
    IMPL(SEC_SERVICE, "ExecStart", "run via /bin/sh -c with specifiers expanded; the - @ + ! prefixes are not handled"),
    IMPL(SEC_SERVICE, "ExecStartPost", "runs after ExecStart is forked; a failure (without '-') kills the service and fails the unit"),
    IMPL(SEC_SERVICE, "Environment", "quoted values and several assignments per line work"),
    IMPL(SEC_SERVICE, "Restart", NULL),
    IMPL(SEC_SERVICE, "RestartSec", NULL),
    IMPL(SEC_SERVICE, "RestartForceExitStatus", NULL),
    IMPL(SEC_SERVICE, "SuccessExitStatus", NULL),
    IMPL(SEC_SERVICE, "ExecStartPre", "run in order before ExecStart; a failure (without '-') fails the start; blocks the manager while running"),
    IMPL(SEC_SERVICE, "ExecStop", "run before SIGTERM (with $MAINPID); blocks the manager while running"),
    IMPL(SEC_SERVICE, "ExecStopPost", "run after the main process exits (with $SERVICE_RESULT, $EXIT_CODE, $EXIT_STATUS)"),
    IMPL(SEC_SERVICE, "ExecReload", "run by `coreinitd reload UNIT` (with $MAINPID)"),
    IMPL(SEC_SERVICE, "TimeoutStartSec", "bounds ExecStartPre=/ExecStartPost=/ExecReload= commands (default 90s; no start-job timeout yet)"),
    IMPL(SEC_SERVICE, "TimeoutSec", "sets TimeoutStartSec= and TimeoutStopSec="),
    IMPL(SEC_SERVICE, "TimeoutStopSec", "bounds ExecStop=/ExecStopPost= and the wait before SIGKILL on stop, restart and shutdown"),
    IMPL(SEC_SERVICE, "KillMode", "only `process` is recognised; anything else signals the whole process group (no cgroups yet)"),
    IMPL(SEC_SERVICE, "Socket", "coreinitd-specific link to the activating .socket unit"),
    PARSED(SEC_SERVICE, "Type", "simple, exec, oneshot, idle, forking, notify honoured; dbus treated as simple (TODO)"),
    PARSED(SEC_SERVICE, "BusName", "TODO: Type=dbus readiness"),
    PARSED(SEC_SERVICE, "NotifyAccess", "none|main|all: who may send sd_notify messages for Type=notify (default main)"),
    PARSED(SEC_SERVICE, "Slice", "TODO: cgroups"),
    PARSED(SEC_SERVICE, "AmbientCapabilities", "TODO: sandboxing"),
    PARSED(SEC_SERVICE, "MemoryDenyWriteExecute", "TODO: sandboxing"),
    PARSED(SEC_SERVICE, "NoNewPrivileges", "TODO: sandboxing"),
    PARSED(SEC_SERVICE, "SystemCallArchitectures", "TODO: seccomp"),
    PARSED(SEC_SERVICE, "Sandbox", "coreinitd-specific; only the sandbox_launch helper uses sandboxing so far"),
    IMPL(SEC_SERVICE, "User", "needs root unless it is the current user"),
    IMPL(SEC_SERVICE, "Group", "needs root unless it is the current group"),
    IMPL(SEC_SERVICE, "SupplementaryGroups", "needs root"),
    IMPL(SEC_SERVICE, "WorkingDirectory", "[-]PATH or ~; also RootDirectory="),
    IMPL(SEC_SERVICE, "RootDirectory", "chroot before dropping privileges (root only)"),
    IMPL(SEC_SERVICE, "EnvironmentFile", "[-]PATH of KEY=VALUE lines; overrides Environment="),
    PARSED(SEC_SERVICE, "PIDFile", "used by Type=forking"),
    PARSED(SEC_SERVICE, "RemainAfterExit", NULL),
    IMPL(SEC_SERVICE, "StandardInput", "null (default), socket (Accept=yes connection), file:PATH; tty/data/fd: not implemented"),
    IMPL(SEC_SERVICE, "StandardOutput", "inherit (default), null, socket, file:/append:/truncate:PATH; journal/syslog/tty fall back to inherit"),
    IMPL(SEC_SERVICE, "StandardError", "like StandardOutput; inherit = same destination as StandardOutput"),
    TODO(SEC_SERVICE, "SyslogIdentifier", "TODO: needs a logging backend"),
    IMPL(SEC_SERVICE, "Nice", "-20..19"),
    IMPL(SEC_SERVICE, "UMask", "octal"),
    IMPL(SEC_SERVICE, "LimitNOFILE", "N, infinity or SOFT:HARD"),
    IMPL(SEC_SERVICE, "LimitCORE", "N, infinity or SOFT:HARD"),
    IMPL(SEC_SERVICE, "LimitNPROC", "N, infinity or SOFT:HARD"),
    TODO(SEC_SERVICE, "CapabilityBoundingSet", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "PrivateTmp", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "PrivateDevices", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "PrivateNetwork", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "ProtectSystem", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "ProtectHome", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "ReadWritePaths", "TODO: sandboxing"),
    TODO(SEC_SERVICE, "ReadOnlyPaths", "TODO: sandboxing"),
    IMPL(SEC_SERVICE, "RuntimeDirectoryMode", "octal mode for RuntimeDirectory= (default 0755)"),
    IMPL(SEC_SERVICE, "StateDirectoryMode", "octal mode for StateDirectory= (default 0755)"),
    IMPL(SEC_SERVICE, "CacheDirectoryMode", "octal mode for CacheDirectory= (default 0755)"),
    IMPL(SEC_SERVICE, "LogsDirectoryMode", "octal mode for LogsDirectory= (default 0755)"),
    IMPL(SEC_SERVICE, "ConfigurationDirectoryMode", "octal mode for ConfigurationDirectory= (default 0755)"),
    IMPL(SEC_SERVICE, "RuntimeDirectoryPreserve", "no (default), yes or restart"),
    IMPL(SEC_SERVICE, "RuntimeDirectory", "under /run (user mode: $XDG_RUNTIME_DIR); removed on stop unless RuntimeDirectoryPreserve="),
    IMPL(SEC_SERVICE, "StateDirectory", "under /var/lib (user mode: $XDG_STATE_HOME)"),
    IMPL(SEC_SERVICE, "CacheDirectory", "under /var/cache (user mode: $XDG_CACHE_HOME)"),
    IMPL(SEC_SERVICE, "LogsDirectory", "under /var/log (user mode: $XDG_STATE_HOME/log)"),
    IMPL(SEC_SERVICE, "ConfigurationDirectory", "under /etc (user mode: $XDG_CONFIG_HOME)"),
    TODO(SEC_SERVICE, "WatchdogSec", NULL),
    IMPL(SEC_SERVICE, "RestartPreventExitStatus", "exit codes, ranges and signal names that suppress Restart="),
    TODO(SEC_SERVICE, "MemoryMax", "TODO: cgroups"),
    TODO(SEC_SERVICE, "CPUQuota", "TODO: cgroups"),
    IMPL(SEC_SERVICE, "OOMScoreAdjust", "-1000..1000"),
    IMPL(SEC_SERVICE, "SendSIGKILL", "no: never escalate to SIGKILL after the stop timeout"),
    IMPL(SEC_SERVICE, "ExecCondition", "exit 1-254 skips the start without failing, 255 or a signal fails it"),

    /* ---- [Socket] ---- */
    IMPL(SEC_SOCKET, "ListenStream", "UNIX paths, IPv4 host:port, [IPv6]:port and a bare port (dual stack); several per unit; specifiers are expanded"),
    IMPL(SEC_SOCKET, "Service", "names the service to activate"),
    IMPL(SEC_SOCKET, "DirectoryMode", "applied to missing parent directories of a UNIX socket"),
    IMPL(SEC_SOCKET, "ExecStartPost", "runs once the socket is listening"),
    IMPL(SEC_SOCKET, "Accept", "Accept=yes starts <name>@N.service from the template <name>@.service per connection (client socket is fd 3)"),
    IMPL(SEC_SOCKET, "FileDescriptorName", "LISTEN_FDNAMES entry for this socket"),
    IMPL(SEC_SOCKET, "SocketMode", "chmod of socket files and FIFOs after creation"),
    IMPL(SEC_SOCKET, "ListenDatagram", "UNIX datagram path or UDP address"),
    IMPL(SEC_SOCKET, "ListenSequentialPacket", "UNIX sequential packet socket path"),
    IMPL(SEC_SOCKET, "ListenFIFO", "FIFO path; kept open read-write; removed at stop only with RemoveOnStop=yes"),
    IMPL(SEC_SOCKET, "ListenNetlink", "FAMILY [GROUP], e.g. route 0 or kobject-uevent 1"),
    IMPL(SEC_SOCKET, "Backlog", "listen() backlog (default SOMAXCONN)"),
    IMPL(SEC_SOCKET, "MaxConnections", "Accept=yes: concurrent instances per socket (default 64); further connections are closed"),
    IMPL(SEC_SOCKET, "MaxConnectionsPerSource", "Accept=yes: concurrent instances per peer IP (TCP) or uid (UNIX)"),
    IMPL(SEC_SOCKET, "KeepAlive", "SO_KEEPALIVE on TCP listeners"),
    IMPL(SEC_SOCKET, "NoDelay", "TCP_NODELAY on TCP listeners"),
    IMPL(SEC_SOCKET, "ReusePort", "SO_REUSEPORT on network sockets"),
    IMPL(SEC_SOCKET, "BindIPv6Only", "default|both|ipv6-only (IPV6_V6ONLY)"),
    IMPL(SEC_SOCKET, "FreeBind", "IP_FREEBIND / IPV6_FREEBIND"),
    IMPL(SEC_SOCKET, "Transparent", "IP_TRANSPARENT (needs CAP_NET_ADMIN; failure is a warning)"),
    IMPL(SEC_SOCKET, "PassCredentials", "SO_PASSCRED on UNIX sockets"),
    IMPL(SEC_SOCKET, "SocketUser", "chown of socket files and FIFOs (needs root unless it is your own id)"),
    IMPL(SEC_SOCKET, "SocketGroup", "chgrp of socket files and FIFOs"),
    IMPL(SEC_SOCKET, "RemoveOnStop", "removes FIFOs and Symlinks= when coreinitd stops (UNIX sockets are always removed)"),
    IMPL(SEC_SOCKET, "Symlinks", "extra names for the first path based listener"),
    IMPL(SEC_SOCKET, "ExecStartPre", "run once before the socket is created; a failure (without '-') means it is not listened on; blocks startup while running"),
    IMPL(SEC_SOCKET, "ExecStopPost", "run once after the socket is closed at shutdown (blocking, 10s per command)"),

    /* ---- [Timer] ---- */
    IMPL(SEC_TIMER, "OnBootSec", "relative to coreinitd start (it is not necessarily the init system)"),
    IMPL(SEC_TIMER, "OnUnitActiveSec", "relative to the service last becoming active (or the timer start)"),
    IMPL(SEC_TIMER, "FixedRandomDelay", "a stable RandomizedDelaySec= offset per timer"),
    IMPL(SEC_TIMER, "Unit", "names the service to trigger"),
    IMPL(SEC_TIMER, "OnCalendar", "calendar expressions: shortcuts, DOW, ranges, steps, lists, ~ (days from the end), UTC"),
    IMPL(SEC_TIMER, "OnActiveSec", "relative to when the timer started"),
    IMPL(SEC_TIMER, "OnStartupSec", "relative to coreinitd start"),
    IMPL(SEC_TIMER, "OnUnitInactiveSec", "relative to the service last becoming inactive"),
    IMPL(SEC_TIMER, "Persistent", "OnCalendar= catch-up after downtime, via a stamp file in the state directory"),
    IMPL(SEC_TIMER, "AccuracySec", "default 100ms (systemd: 1min)"),
    IMPL(SEC_TIMER, "RandomizedDelaySec", "random extra delay up to this long"),
    PARSED(SEC_TIMER, "WakeSystem", "parsed, ignored: coreinitd cannot wake the system"),
    PARSED(SEC_TIMER, "RemainAfterElapse", "parsed; elapsed timers always stay loaded"),

    /* ---- [Install] ---- */
    IMPL(SEC_INSTALL, "WantedBy", "used by `coreinitd enable|disable` to create <target>.wants/ links (the verb itself is not read at boot)"),
    IMPL(SEC_INSTALL, "RequiredBy", "used by `coreinitd enable|disable` to create <target>.requires/ links"),
    TODO(SEC_INSTALL, "Alias", NULL),
    TODO(SEC_INSTALL, "Also", NULL),
    TODO(SEC_INSTALL, "DefaultInstance", NULL),
};

#define VERB_COUNT (sizeof(verbs) / sizeof(verbs[0]))

const char *unit_section_name(UnitSection section) {
    switch (section) {
        case UNIT_SECTION_UNIT:    return "Unit";
        case UNIT_SECTION_SERVICE: return "Service";
        case UNIT_SECTION_SOCKET:  return "Socket";
        case UNIT_SECTION_INSTALL: return "Install";
        case UNIT_SECTION_TIMER:   return "Timer";
        case UNIT_SECTION_NONE:
        case UNIT_SECTION_UNKNOWN:
        default:                   return "?";
    }
}

/* Table keys ending in '*' match any key with that prefix (Condition*, Assert*). */
static int key_matches(const char *pattern, const char *key) {
    size_t len = strlen(pattern);
    if (len > 0 && pattern[len - 1] == '*')
        return strncasecmp(pattern, key, len - 1) == 0;
    return strcasecmp(pattern, key) == 0;
}

static const VerbInfo *lookup(UnitSection section, const char *key) {
    for (size_t i = 0; i < VERB_COUNT; i++) {
        if (verbs[i].section == section && key_matches(verbs[i].key, key))
            return &verbs[i];
    }
    return NULL;
}

static const VerbInfo *lookup_any_section(const char *key) {
    for (size_t i = 0; i < VERB_COUNT; i++) {
        if (key_matches(verbs[i].key, key))
            return &verbs[i];
    }
    return NULL;
}

VerbClass unit_verb_classify(UnitSection section, const char *key, char *msg, size_t msg_len) {
    if (msg && msg_len > 0)
        msg[0] = '\0';
    if (!key || !msg || msg_len == 0)
        return VERB_CLASS_OK;

    /* systemd ignores vendor extension keys on purpose. */
    if (strncasecmp(key, "X-", 2) == 0)
        return VERB_CLASS_OK;

    if (section == UNIT_SECTION_NONE || section == UNIT_SECTION_UNKNOWN) {
        snprintf(msg, msg_len,
                 "appears outside a known [Section]; systemd would ignore it "
                 "(coreinitd accepts it only for simple fixture files)");
        return VERB_CLASS_NO_SECTION;
    }

    const VerbInfo *info = lookup(section, key);
    if (info) {
        switch (info->status) {
            case VERB_IMPLEMENTED:
                return VERB_CLASS_OK;
            case VERB_PARSED_ONLY:
                snprintf(msg, msg_len, "is parsed but has no effect yet: %s",
                         info->note ? info->note : "no runtime support yet");
                return VERB_CLASS_PARSED_ONLY;
            case VERB_UNIMPLEMENTED:
                snprintf(msg, msg_len, "is not implemented yet%s%s",
                         info->note ? ". " : "", info->note ? info->note : "");
                return VERB_CLASS_UNIMPLEMENTED;
        }
    }

    const VerbInfo *other = lookup_any_section(key);
    if (other) {
        snprintf(msg, msg_len, "belongs in [%s], not [%s]; coreinitd ignores it here",
                 unit_section_name(other->section), unit_section_name(section));
        return VERB_CLASS_WRONG_SECTION;
    }

    snprintf(msg, msg_len, "is not a key coreinitd recognises (typo, or a systemd verb not listed yet)");
    return VERB_CLASS_UNKNOWN;
}

static const char *status_name(VerbStatus status) {
    switch (status) {
        case VERB_IMPLEMENTED:   return "implemented";
        case VERB_PARSED_ONLY:   return "parsed-only";
        case VERB_UNIMPLEMENTED: return "unimplemented";
    }
    return "?";
}

void unit_verbs_print_table(FILE *out) {
    if (!out)
        out = stdout;

    fprintf(out, "SECTION\tVERB\tSTATUS\tNOTE\n");
    for (size_t i = 0; i < VERB_COUNT; i++) {
        fprintf(out, "%s\t%s\t%s\t%s\n",
                unit_section_name(verbs[i].section), verbs[i].key,
                status_name(verbs[i].status), verbs[i].note ? verbs[i].note : "-");
    }
}
