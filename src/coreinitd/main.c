// main.c — coreinitd unified daemon with event loop + integrated timer handling
//           systemd executor + socket activation
// 2025,2026 (C) genr8eofl - @ gentoo libera IRC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <sys/types.h>
#include <systemd/sd-event.h>
#include "unit_loader.h"
#include "unit_verbs.h"
#include "control.h"
#include "enable.h"
#include "dependency.h"
#include "config.h"
#include "unit_paths.h"

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "unknown"
#endif

static CoreinitdConfig config;
/* Units read from files first, then room for template instances created on demand. */
static Unit loaded_units[COREINITD_MAX_UNITS_CAPACITY + COREINITD_MAX_INSTANCES];
static size_t unit_count = 0;

typedef struct {
    const char *config_path;
    const char *unit_dir_override;
    const char *drop_in_dir;
    const char *boot_target;   /* --target: start only this target's closure */
    const char *show_unit;
    int list_units;
    int list_verbs;
    int verbose;
    int no_control;
    const char *control_socket;
    int cmd_argc;           /* >0: act as a client for the running daemon */
    char **cmd_argv;
    int check_only;
    int no_services;
    int no_sockets;
    int no_timers;
    int run_for_sec;
    int timer_fires;
    UnitMode mode;          /* --user / --system: search path instead of the configured unit_dir */
} CoreinitdCliOptions;

#include "service_manager.h"
#include "job.h"
#include "notify.h"
#include <sys/prctl.h>
#include "socket_activation.h"
#include "logging.h"
#include "timerd.h"
#include "event_loop.h"


/* The socket unit that activates `service` (its Service= names it, or foo.socket sits next to
 * foo.service), if any. Such a service waits for its socket instead of starting at boot. */
static const Unit *socket_for_service(const Unit *service) {
    const char *sb = strrchr(service->name, '/');
    sb = sb ? sb + 1 : service->name;
    size_t slen = strlen(sb);
    if (slen < 9 || strcmp(sb + slen - 8, ".service") != 0)
        return NULL;
    for (size_t i = 0; i < unit_count; i++) {
        const Unit *s = &loaded_units[i];
        if (s->type != UNIT_SOCKET)
            continue;
        if (s->service[0]) {
            const char *named = strrchr(s->service, '/');
            named = named ? named + 1 : s->service;
            if (strcmp(named, sb) == 0 || (!strchr(named, '.') && strncmp(named, sb, slen - 8) == 0 && strlen(named) == slen - 8))
                return s;
            continue;
        }
        const char *nb = strrchr(s->name, '/');
        nb = nb ? nb + 1 : s->name;
        size_t nlen = strlen(nb);
        if (nlen > 7 && strcmp(nb + nlen - 7, ".socket") == 0 && nlen - 7 == slen - 8 && strncmp(nb, sb, nlen - 7) == 0)
            return s;
    }
    return NULL;
}

static const char *unit_type_name(UnitType type) {
    switch (type) {
        case UNIT_SERVICE: return "service";
        case UNIT_SOCKET: return "socket";
        case UNIT_TIMER: return "timer";
        case UNIT_TARGET: return "target";
        case UNIT_UNKNOWN:
        default: return "unknown";
    }
}

static void print_help(const char *argv0) {
    printf("coreinitd - small systemd-like service/socket/timer daemon\n\n");
    printf("Usage:\n");
    printf("  %s [OPTIONS]                 Run the daemon\n", argv0);
    printf("  %s [OPTIONS] COMMAND [ARGS]  Control a running daemon\n\n", argv0);
    printf("Core options:\n");
    printf("  -h, --help                 Show this help text and exit\n");
    printf("  -V, --version              Show version and exit\n");
    printf("  -c, --config PATH          Read config from PATH (default: %s or COREINITD_CONFIG)\n", COREINITD_DEFAULT_CONFIG_PATH);
    printf("  -u, --unit-dir DIR         Override the configured unit directory\n");
    printf("      --user                 Per-user manager: search $XDG_CONFIG_HOME/coreinitd/user, .../systemd/user,\n");
    printf("                             /etc/coreinitd/user, /etc/systemd/user, /usr/lib/coreinitd/user (first match wins)\n");
    printf("      --system               System manager: search /etc/coreinitd/system, /usr/lib/coreinitd/system\n");
    printf("      --target NAME          Start only NAME (e.g. default.target) and what it pulls in;\n");
    printf("                             without it every unit is started (unless a default.target file exists)\n");
    printf("      --drop-in DIR          Load extra unit snippets from DIR after the main unit dir\n");
    printf("      --check                Parse configuration and unit files, then exit\n");
    printf("      --list-units           Parse units and print a compact unit table\n");
    printf("      --list-verbs           Print which unit-file verbs are implemented, parsed-only or missing\n");
    printf("  -v, --verbose              Warn about unit-file verbs that are unknown or not handled yet\n");
    printf("      --show-unit UNIT       Print parsed fields for UNIT (name or path)\n\n");
    printf("Daemon/test controls:\n");
    printf("      --no-services          Do not auto-start plain .service units\n");
    printf("      --no-sockets           Do not listen on .socket units\n");
    printf("      --no-timers            Do not schedule .timer units\n");
    printf("      --run-for-sec SEC      Leave the event loop after SEC seconds (test/smoke mode)\n");
    printf("      --timer-fires N        Leave after N timer callbacks (tests OnUnitActiveSec recurrence)\n\n");
    printf("      --no-control           Do not open the control socket\n");
    printf("      --control-socket PATH  Control socket to listen on / connect to\n");
    printf("                             (default: $COREINITD_SOCKET, $XDG_RUNTIME_DIR/coreinitd/control.sock,\n");
    printf("                              /run/coreinitd/control.sock for root)\n\n");
    printf("Commands (talk to the running daemon; exit code 3 = not active / daemon not running):\n");
    printf("  start UNIT                 Start a service (or open a socket / schedule a timer)\n");
    printf("  stop UNIT                  Stop a service (SIGTERM, then SIGKILL after TimeoutStopSec=)\n");
    printf("  restart UNIT               Stop and start a service\n");
    printf("  reload UNIT                Run the service's ExecReload= commands\n");
    printf("  status [UNIT]              Show one unit, or a table of all units\n");
    printf("  daemon-reload              Re-read the unit files (changed units are updated in place)\n");
    printf("  set-environment VAR=VALUE...   Set variables in the manager environment\n");
    printf("  unset-environment VAR...       Remove variables from the manager environment\n");
    printf("  show-environment               Print the manager environment\n\n");
    printf("Argument roadmap:\n");
    printf("  cat UNIT, verify UNIT, reload,\n");
    printf("  daemon --foreground, --log-level LEVEL, --pid-file PATH, --state-dir DIR,\n");
    printf("  timer trigger UNIT, timer list, socket list, socket fdinfo UNIT,\n");
    printf("  --root DIR, --set KEY=VALUE, --dry-run.\n");
}

static void print_version(void) {
    printf("coreinitd %s\n", PROJECT_VERSION);
}

static int parse_positive_int(const char *label, const char *value, int *out) {
    char *end = NULL;
    errno = 0;
    long parsed = strtol(value, &end, 10);
    if (errno || end == value || *end != '\0' || parsed <= 0 || parsed > 86400) {
        fprintf(stderr, "[coreinitd-main] Invalid %s: %s\n", label, value);
        return -1;
    }
    *out = (int)parsed;
    return 0;
}

static int parse_cli(int argc, char **argv, CoreinitdCliOptions *opts) {
    memset(opts, 0, sizeof(*opts));

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_help(argv[0]);
            exit(0);
        } else if (strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0) {
            print_version();
            exit(0);
        } else if (strcmp(arg, "-c") == 0 || strcmp(arg, "--config") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a path\n", arg);
                return -1;
            }
            opts->config_path = argv[i];
        } else if (strcmp(arg, "-u") == 0 || strcmp(arg, "--unit-dir") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a directory\n", arg);
                return -1;
            }
            opts->unit_dir_override = argv[i];
        } else if (strcmp(arg, "--drop-in") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a directory\n", arg);
                return -1;
            }
            opts->drop_in_dir = argv[i];
        } else if (strcmp(arg, "--target") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a target name\n", arg);
                return -1;
            }
            opts->boot_target = argv[i];
        } else if (strcmp(arg, "--show-unit") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a unit name or path\n", arg);
                return -1;
            }
            opts->show_unit = argv[i];
        } else if (strcmp(arg, "--run-for-sec") == 0) {
            if (++i >= argc || parse_positive_int("--run-for-sec", argv[i], &opts->run_for_sec) < 0)
                return -1;
        } else if (strcmp(arg, "--timer-fires") == 0) {
            if (++i >= argc || parse_positive_int("--timer-fires", argv[i], &opts->timer_fires) < 0)
                return -1;
        } else if (strcmp(arg, "--check") == 0) {
            opts->check_only = 1;
        } else if (strcmp(arg, "--list-units") == 0) {
            opts->list_units = 1;
        } else if (strcmp(arg, "--list-verbs") == 0) {
            opts->list_verbs = 1;
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            opts->verbose = 1;
        } else if (strcmp(arg, "--user") == 0) {
            opts->mode = UNIT_MODE_USER;
        } else if (strcmp(arg, "--system") == 0) {
            opts->mode = UNIT_MODE_SYSTEM;
        } else if (strcmp(arg, "--no-services") == 0) {
            opts->no_services = 1;
        } else if (strcmp(arg, "--no-sockets") == 0) {
            opts->no_sockets = 1;
        } else if (strcmp(arg, "--no-timers") == 0) {
            opts->no_timers = 1;
        } else if (strcmp(arg, "--no-control") == 0) {
            opts->no_control = 1;
        } else if (strcmp(arg, "--control-socket") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "%s requires a path\n", arg);
                return -1;
            }
            opts->control_socket = argv[i];
        } else if (control_is_command(arg) || enable_is_verb(arg)) {
            /* Everything from here on belongs to the command. */
            opts->cmd_argc = argc - i;
            opts->cmd_argv = argv + i;
            break;
        } else {
            fprintf(stderr, "Unknown option: %s\nTry '%s --help'.\n", arg, argv[0]);
            return -1;
        }
    }

    return 0;
}

static int unit_name_matches(const Unit *unit, const char *needle) {
    const char *slash = strrchr(unit->name, '/');
    const char *base = slash ? slash + 1 : unit->name;
    return strcmp(unit->name, needle) == 0 || strcmp(base, needle) == 0;
}

static void print_unit_list(void) {
    printf("TYPE\tNAME\tDESCRIPTION\n");
    for (size_t i = 0; i < unit_count; i++) {
        printf("%s\t%s\t%s\n", unit_type_name(loaded_units[i].type),
               loaded_units[i].name,
               loaded_units[i].description[0] ? loaded_units[i].description : "-");
    }
}

static void print_string_list(const char *label, const UnitStringList *list) {
    for (size_t i = 0; i < list->count; i++)
        printf("%s[%zu]=%s\n", label, i, list->values[i]);
}

static void print_string_field(const char *label, const char *value) {
    if (value[0])
        printf("%s=%s\n", label, value);
}

static void print_bool_field(const char *label, int is_set, int value) {
    if (is_set)
        printf("%s=%s\n", label, value ? "true" : "false");
}

static const char *unit_activation_target(const Unit *unit, char *buf, size_t buf_len) {
    if (unit->type == UNIT_SERVICE) {
        if (strcasecmp(unit->type_name, "dbus") == 0 && unit->bus_name[0]) {
            snprintf(buf, buf_len, "dbus://%s", unit->bus_name);
            return buf;
        }
        return unit->exec_start;
    }

    if (unit->type == UNIT_SOCKET)
        return unit->listen_stream;

    if (unit->type == UNIT_TIMER)
        return unit->timer_unit;

    return "";
}

static int print_unit_details(const char *needle) {
    for (size_t i = 0; i < unit_count; i++) {
        Unit *u = &loaded_units[i];
        if (!unit_name_matches(u, needle)) continue;

        printf("Name=%s\n", u->name);
        printf("Type=%s\n", unit_type_name(u->type));

        puts("[Unit]");
        print_string_field("Description", u->description);
        print_string_list("After", &u->after);
        print_string_list("Documentation", &u->documentation);
        print_string_list("PartOf", &u->part_of);
        print_string_list("Requires", &u->requires);
        print_string_list("Wants", &u->wants);
        print_string_list("Before", &u->before);
        if (u->start_limit_burst > 0)
            printf("StartLimitBurst=%d\n", u->start_limit_burst);
        print_string_field("StartLimitIntervalSec", u->start_limit_interval_sec);

        if (u->type == UNIT_SERVICE) {
            puts("[Service]");
            print_string_list("AmbientCapabilities", &u->ambient_capabilities);
            print_string_field("BusName", u->bus_name);
            print_string_list("Environment", &u->environment);
            print_string_list("ExecReload", &u->exec_reload);
            print_string_field("ExecStart", u->exec_start);
            print_string_list("ExecStartPost", &u->exec_start_post);
            print_string_list("ExecStartPre", &u->exec_start_pre);
            print_string_list("ExecStop", &u->exec_stop);
            print_string_list("ExecStopPost", &u->exec_stop_post);
            print_string_field("KillMode", u->kill_mode);
            print_bool_field("MemoryDenyWriteExecute", u->memory_deny_write_execute_set, u->memory_deny_write_execute);
            print_bool_field("NoNewPrivileges", u->no_new_privileges_set, u->no_new_privileges);
            print_string_field("NotifyAccess", u->notify_access);
            print_string_field("Restart", u->restart);
            print_string_list("RestartForceExitStatus", &u->restart_force_exit_status);
            print_string_field("RestartSec", u->restart_sec);
            print_bool_field("Sandbox", u->sandbox_set, u->sandbox);
            print_string_field("Slice", u->slice);
            print_string_field("Socket", u->socket_unit);
            print_string_list("SuccessExitStatus", &u->success_exit_status);
            print_string_field("SystemCallArchitectures", u->system_call_architectures);
            print_string_field("TimeoutStopSec", u->timeout_stop_sec);
            print_string_field("TypeName", u->type_name);
        } else if (u->type == UNIT_SOCKET) {
            puts("[Socket]");
            print_bool_field("Accept", u->accept_set, u->accept);
            print_string_field("DirectoryMode", u->directory_mode);
            print_string_field("FileDescriptorName", u->file_descriptor_name);
            print_string_field("ListenStream", u->listen_stream);
            print_string_field("Service", u->service);
            print_string_field("SocketMode", u->socket_mode);
        } else if (u->type == UNIT_TIMER) {
            puts("[Timer]");
            print_string_field("OnBootSec", u->on_boot_sec);
            print_string_field("OnUnitActiveSec", u->on_active_sec);
            print_string_field("Unit", u->timer_unit);
        }

        if (u->wanted_by.count > 0) {
            puts("[Install]");
            print_string_list("WantedBy", &u->wanted_by);
        }

        return 0;
    }

    fprintf(stderr, "[coreinitd-main] Unit not found: %s\n", needle);
    return 1;
}

static int on_run_for_timeout(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    (void)userdata;
    fprintf(stderr, "[coreinitd-main] --run-for-sec timeout reached, shutting down\n");
    sd_event_source_unref(s);
    event_loop_request_shutdown();
    return 0;
}

static int schedule_run_for_timeout(int seconds) {
    if (seconds <= 0) return 0;

    uint64_t now;
    int r = sd_event_now(event, CLOCK_MONOTONIC, &now);
    if (r < 0) {
        fprintf(stderr, "[coreinitd-main] Failed to get event time: %s\n", strerror(-r));
        return r;
    }

    sd_event_source *source = NULL;
    r = sd_event_add_time(event, &source, CLOCK_MONOTONIC,
                          now + (uint64_t)seconds * 1000000, 0,
                          on_run_for_timeout, NULL);
    if (r < 0) {
        fprintf(stderr, "[coreinitd-main] Failed to add --run-for-sec timer: %s\n", strerror(-r));
        return r;
    }

    fprintf(stderr, "[coreinitd-main] Will stop after %d second(s)\n", seconds);
    return 0;
}

/* The unit set being filled by the scan functions below (the live table, or a scratch copy for reload). */
static char search_dirs[UNIT_DIRS_MAX][UNIT_PATH_MAX];
static size_t search_count = 0;
static Unit *scan_units = NULL;
static size_t scan_count = 0;

static int load_units_from_dir(const char *dir, const char *label, int search_path) {
    DIR *d = opendir(dir);
    if (!d && search_path && errno == ENOENT)
        return 0;                                     /* an optional search-path directory */
    if (!d) {
        fprintf(stderr, "[coreinitd] Failed to open %s unit directory %s: %s\n",
                label, dir, strerror(errno));
        return -1;
    }

    struct dirent *ent;
    while ((ent = readdir(d))) {
        /* Only files named like units; "x.target.wants" directories are read separately. */
        static const char *const suffixes[] = { ".service", ".socket", ".target", ".timer" };
        size_t nlen = strlen(ent->d_name);
        int is_unit_file = 0;
        for (size_t s = 0; s < sizeof(suffixes) / sizeof(*suffixes); s++) {
            size_t sl = strlen(suffixes[s]);
            if (nlen > sl && strcmp(ent->d_name + nlen - sl, suffixes[s]) == 0)
                is_unit_file = 1;
        }
        if (!is_unit_file) continue;

        if (scan_count >= config.max_units) {
            fprintf(stderr, "[coreinitd] Unit limit reached (%zu)\n", config.max_units);
            break;
        }

        /* In a search path the first directory with a unit of this name wins. */
        int shadowed = 0;
        for (size_t k = 0; search_path && k < scan_count; k++) {
            const char *sl = strrchr(scan_units[k].name, '/');
            if (strcmp(sl ? sl + 1 : scan_units[k].name, ent->d_name) == 0)
                shadowed = 1;
        }
        if (shadowed) {
            fprintf(stderr, "[coreinitd] %s in %s is shadowed by an earlier directory\n", ent->d_name, dir);
            continue;
        }

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        const char *type_str = "unknown";

        if (load_unit(path, &scan_units[scan_count]) == 0) {
            switch (scan_units[scan_count].type) {
                case UNIT_SERVICE: type_str = "service"; break;
                case UNIT_SOCKET: type_str = "socket "; break;
                case UNIT_TIMER: type_str = "timer  "; break;
                case UNIT_TARGET: type_str = "target "; break;
                default: break;
            }
            char target[256];
            fprintf(stderr, "[coreinitd] Loaded %s %s unit: %s → %s\n",
                label, type_str, ent->d_name,
                unit_activation_target(&scan_units[scan_count], target, sizeof(target)));
            scan_count++;
        } else {
            fprintf(stderr, "[coreinitd] Failed to load %s unit %s\n", label, ent->d_name);
        }
    }

    closedir(d);
    return 0;
}

#define BUILTIN_PREFIX "(builtin)/"

static int is_builtin_unit(const Unit *u) {
    return strncmp(u->name, BUILTIN_PREFIX, strlen(BUILTIN_PREFIX)) == 0;
}

static int list_mentions(const UnitStringList *list, const char *name) {
    size_t cursor = 0;
    char word[UNIT_VALUE_LEN];
    while (dependency_next_name(list, &cursor, word, sizeof(word)))
        if (strcmp(word, name) == 0)
            return 1;
    return 0;
}

static int unit_mentions(const Unit *u, const char *name) {
    return list_mentions(&u->after, name) || list_mentions(&u->before, name) ||
           list_mentions(&u->requires, name) || list_mentions(&u->wants, name) ||
           list_mentions(&u->part_of, name) || list_mentions(&u->wanted_by, name) ||
           list_mentions(&u->required_by, name);
}

/*
 * Targets coreinitd knows without a file. One is created only when something refers to it
 * (After=/Wants=/WantedBy=..., or --target), so the unit table is not filled with unused entries.
 * Other targets that no file defines (network.target, ...) are simply ignored by the dependency code.
 */
static void add_builtin_targets(const char *requested) {
    static const char *const builtin[] = {
        "default.target", "basic.target", "sysinit.target", "multi-user.target",
        "sockets.target", "timers.target", "graphical-session.target", NULL
    };

    for (size_t b = 0; builtin[b]; b++) {
        const char *name = builtin[b];
        if (dependency_find(scan_units, scan_count, name))
            continue;                                   /* a unit file defines it */

        int referenced = requested && strcmp(requested, name) == 0;
        /* ...or a .wants/.requires directory for it exists (handled by the caller via --target / enable) */
        for (size_t i = 0; i < scan_count && !referenced; i++)
            referenced = unit_mentions(&scan_units[i], name);
        if (!referenced)
            continue;

        if (scan_count >= config.max_units || scan_count >= COREINITD_MAX_UNITS_CAPACITY) {
            fprintf(stderr, "[coreinitd] No room for built-in target %s (unit limit)\n", name);
            continue;
        }
        Unit *u = &scan_units[scan_count++];
        memset(u, 0, sizeof(*u));
        u->type = UNIT_TARGET;
        snprintf(u->name, sizeof(u->name), BUILTIN_PREFIX "%s", name);
        snprintf(u->description, sizeof(u->description), "built-in target");
        fprintf(stderr, "[coreinitd] Added built-in target %s\n", name);
    }
}

/* <unit>.wants/ and <unit>.requires/ directories hold links created by `coreinitd enable`:
 * every entry is an implicit Wants=/Requires= of <unit>. */
static void load_dependency_dir(Unit *u, const char *dir, int strong) {
    const char *base = strrchr(u->name, '/');
    base = base ? base + 1 : u->name;

    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.%s", dir, base, strong ? "requires" : "wants");
    DIR *d = opendir(path);
    if (!d)
        return;

    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.')
            continue;
        if (unit_add_dependency(u, strong, ent->d_name) < 0) {
            fprintf(stderr, "[coreinitd] %s: too many entries in %s, ignoring %s\n", base, path, ent->d_name);
            continue;
        }
        fprintf(stderr, "[coreinitd] %s %s %s (from %s)\n", base, strong ? "requires" : "wants", ent->d_name, path);
    }
    closedir(d);
}

static void load_dependency_dirs(const char *drop_in_dir) {
    for (size_t i = 0; i < scan_count; i++) {
        for (int strong = 0; strong < 2; strong++) {
            for (size_t k = 0; k < search_count; k++)
                load_dependency_dir(&scan_units[i], search_dirs[k], strong);
            if (drop_in_dir && drop_in_dir[0])
                load_dependency_dir(&scan_units[i], drop_in_dir, strong);
        }
    }
}

static int load_all_units_into(Unit *dest, size_t *count, const char *drop_in_dir, const char *requested_target) {
    scan_units = dest;
    scan_count = 0;

    int rc = 0;
    for (size_t k = 0; k < search_count && rc == 0; k++)
        if (load_units_from_dir(search_dirs[k], "main", search_count > 1) < 0)
            rc = -1;
    if (rc == 0 && drop_in_dir && drop_in_dir[0] && load_units_from_dir(drop_in_dir, "drop-in", 0) < 0)
        rc = -1;

    if (rc == 0) {
        add_builtin_targets(requested_target);
        load_dependency_dirs(drop_in_dir);
    }
    *count = scan_count;
    return rc;
}

static int load_all_units(const char *drop_in_dir, const char *requested_target) {
    int rc = load_all_units_into(loaded_units, &unit_count, drop_in_dir, requested_target);
    for (size_t i = unit_count; i < COREINITD_MAX_UNITS_CAPACITY; i++)
        loaded_units[i].type = UNIT_UNKNOWN;      /* free slots, filled by daemon-reload */
    return rc;
}


/* ---- daemon-reload ------------------------------------------------------------------------ */

static const char *reload_drop_in = NULL;
static const char *reload_target = NULL;
static int reload_sockets = 1, reload_timers = 1;

static const char *base_of(const char *name) {
    const char *slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

static void clear_slot(Unit *u) {
    memset(u, 0, sizeof(*u));
    u->type = UNIT_UNKNOWN;
}

/*
 * Re-read the unit files and bring the live table in line with them, without moving any Unit
 * (services, jobs, sockets and timers all hold pointers into the table):
 *   - a changed unit is overwritten in place; a running service keeps running and uses the new
 *     definition for its next start (and its stop commands), like systemd;
 *   - a new unit takes a free slot; new sockets and timers start right away;
 *   - a unit whose file is gone is dropped unless it is still running.
 * A changed socket or timer that was active is restarted so it picks up the new settings.
 */
static int reload_units(char *msg, size_t len) {
    Unit *fresh = calloc(COREINITD_MAX_UNITS_CAPACITY, sizeof(*fresh));
    unsigned char *used = calloc(COREINITD_MAX_UNITS_CAPACITY, 1);
    if (!fresh || !used) {
        free(fresh);
        free(used);
        snprintf(msg, len, "daemon-reload: out of memory\n");
        return 1;
    }
    size_t fresh_count = 0;
    if (load_all_units_into(fresh, &fresh_count, reload_drop_in, reload_target) < 0) {
        free(fresh);
        free(used);
        snprintf(msg, len, "daemon-reload: cannot read the unit directory %s; nothing changed\n", config.unit_dir);
        return 1;
    }

    int changed = 0, added = 0, removed = 0, kept = 0, unchanged = 0;
    char stale[256] = "";

    for (size_t i = 0; i < unit_count; i++) {
        Unit *old = &loaded_units[i];
        if (!old->name[0] || old->type == UNIT_UNKNOWN)
            continue;

        size_t j = 0;
        for (; j < fresh_count; j++)
            if (!used[j] && fresh[j].type == old->type && strcmp(base_of(fresh[j].name), base_of(old->name)) == 0)
                break;

        if (j < fresh_count) {
            used[j] = 1;
            fresh[j].target_active = old->target_active;       /* runtime state, not configuration */
            fresh[j].instance = old->instance;
            if (memcmp(old, &fresh[j], sizeof(*old)) == 0) {
                unchanged++;
                continue;
            }
            int sock_on = old->type == UNIT_SOCKET && socket_activation_is_listening(old);
            int timer_on = old->type == UNIT_TIMER && timerd_is_active(old);
            if (sock_on)
                socket_activation_stop_unit(old);
            if (timer_on)
                timerd_stop_unit(old);
            memcpy(old, &fresh[j], sizeof(*old));
            if (sock_on)
                socket_activation_start_unit(old);
            if (timer_on)
                timerd_start_unit(old);
            if (old->type == UNIT_SERVICE && service_manager_is_busy(old) && strlen(stale) < 150) {
                strncat(stale, stale[0] ? ", " : "", sizeof(stale) - strlen(stale) - 1);
                strncat(stale, base_of(old->name), sizeof(stale) - strlen(stale) - 1);
            }
            fprintf(stderr, "[coreinitd] Reloaded %s\n", old->name);
            changed++;
            continue;
        }

        /* the file is gone */
        if (old->type == UNIT_SERVICE) {
            if (job_unit_in_use(old) || service_manager_release(old) < 0) {
                fprintf(stderr, "[coreinitd] %s has no unit file any more but is still running; kept\n", old->name);
                kept++;
                continue;
            }
        } else if (old->type == UNIT_SOCKET) {
            socket_activation_stop_unit(old);
        } else if (old->type == UNIT_TIMER) {
            timerd_stop_unit(old);
        }
        fprintf(stderr, "[coreinitd] Removed %s (no unit file)\n", old->name);
        clear_slot(old);
        removed++;
    }

    size_t live = 0;
    for (size_t i = 0; i < COREINITD_MAX_UNITS_CAPACITY; i++)
        if (loaded_units[i].name[0])
            live++;

    for (size_t j = 0; j < fresh_count; j++) {
        if (used[j])
            continue;
        if (live >= config.max_units) {
            fprintf(stderr, "[coreinitd] Unit limit reached (%zu); %s not loaded\n", config.max_units, fresh[j].name);
            continue;
        }
        size_t slot = 0;
        while (slot < COREINITD_MAX_UNITS_CAPACITY && loaded_units[slot].name[0])
            slot++;
        if (slot >= COREINITD_MAX_UNITS_CAPACITY)
            break;
        Unit *u = &loaded_units[slot];
        memcpy(u, &fresh[j], sizeof(*u));
        if (slot >= unit_count)
            unit_count = slot + 1;
        live++;
        added++;
        fprintf(stderr, "[coreinitd] Loaded new %s\n", u->name);
        if (u->type == UNIT_SOCKET && reload_sockets)
            socket_activation_start_unit(u);
        else if (u->type == UNIT_TIMER && reload_timers)
            timerd_start_unit(u);
    }

    free(fresh);
    free(used);
    int n = snprintf(msg, len, "Reloaded: %d changed, %d added, %d removed, %d unchanged", changed, added, removed, unchanged);
    if (kept && n > 0 && (size_t)n < len)
        n += snprintf(msg + n, len - (size_t)n, ", %d kept (still running)", kept);
    if (stale[0] && n > 0 && (size_t)n < len)
        n += snprintf(msg + n, len - (size_t)n, "\nRunning services use the new settings after their next restart: %s", stale);
    if (n > 0 && (size_t)n < len - 1)
        snprintf(msg + n, len - (size_t)n, "\n");
    return 0;
}

/* Load the config (the per-user file in --user mode, if there is one) and work out the unit search path. */
static int setup_config_and_dirs(const CoreinitdCliOptions *cli) {
    char user_conf[UNIT_PATH_MAX];
    const char *config_path = cli->config_path;
    if (!config_path && !getenv("COREINITD_CONFIG") && cli->mode == UNIT_MODE_USER) {
        if (unit_paths_user_config(user_conf, sizeof(user_conf)))
            config_path = user_conf;
        else {
            coreinitd_config_defaults(&config);      /* no ./etc/coreinitd.conf for a per-user manager */
            config_path = NULL;
        }
        if (config_path && coreinitd_config_load(config_path, &config) < 0)
            return -1;
    } else if (!config_path && cli->mode == UNIT_MODE_SYSTEM && !getenv("COREINITD_CONFIG") &&
               access("/etc/coreinitd/coreinitd.conf", R_OK) == 0) {
        if (coreinitd_config_load("/etc/coreinitd/coreinitd.conf", &config) < 0)
            return -1;
    } else if (!config_path && cli->mode != UNIT_MODE_CONFIG && !getenv("COREINITD_CONFIG")) {
        coreinitd_config_defaults(&config);
    } else if (coreinitd_config_load(config_path ? config_path : coreinitd_config_path(), &config) < 0) {
        return -1;
    }
    search_count = unit_paths_build(cli->mode, cli->unit_dir_override, config.unit_dir, search_dirs, UNIT_DIRS_MAX);
    if (search_count > 0)
        snprintf(config.unit_dir, sizeof(config.unit_dir), "%s", search_dirs[0]);
    return 0;
}

// ─────────────────
// Main Entry Point
// ─────────────────
int main(int argc, char **argv) {
    CoreinitdCliOptions cli;
    if (parse_cli(argc, argv, &cli) < 0)
        return 2;

    if (cli.list_verbs) {
        unit_verbs_print_table(stdout);
        return 0;
    }

    if (cli.cmd_argc > 0 && enable_is_verb(cli.cmd_argv[0])) {
        /* Offline verbs: they edit the unit directory, no daemon needed. */
        if (setup_config_and_dirs(&cli) < 0)
            return 1;
        /* write the links next to the first named unit file, else into the first directory */
        const char *dir = search_dirs[0];
        for (int i = 1; i < cli.cmd_argc; i++) {
            char file[300];
            const char *a = cli.cmd_argv[i];
            snprintf(file, sizeof(file), "%s%s", a, strrchr(a, '.') ? "" : ".service");
            const char *found = unit_paths_find(search_dirs, search_count, file);
            if (found) {
                dir = found;
                break;
            }
        }
        return enable_command(dir, cli.cmd_argc, cli.cmd_argv);
    }

    if (cli.cmd_argc > 0)
        return control_client(cli.control_socket, cli.cmd_argc, cli.cmd_argv);

    coreinitd_set_verbose(cli.verbose);

    fprintf(stderr, "[coreinitd-main] Starting...\n");

    if (setup_config_and_dirs(&cli) < 0)
        return 1;
    coreinitd_config_set_active(&config);
    fprintf(stderr, "[coreinitd-main] Config: UNIT_DIR=%s MAX_UNITS=%zu MAX_SERVICES=%zu MAX_SOCKETS=%zu\n",
            config.unit_dir, config.max_units, config.max_services, config.max_sockets);
    for (size_t k = 1; k < search_count; k++)
        fprintf(stderr, "[coreinitd-main] Also searching %s\n", search_dirs[k]);

    // Parses and loads .service, .socket, .timer files
    if (load_all_units(cli.drop_in_dir, cli.boot_target) < 0)
        return 1;

    if (cli.list_units) {
        print_unit_list();
        return 0;
    }

    if (cli.show_unit)
        return print_unit_details(cli.show_unit);

    if (cli.check_only) {
        fprintf(stderr, "[coreinitd-main] Check OK: parsed %zu unit(s) from %s\n",
                unit_count, config.unit_dir);
        return 0;
    }

    /* Daemons that double-fork get re-parented to us, so their exit is reported through SIGCHLD. */
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0)
        perror("prctl(PR_SET_CHILD_SUBREAPER)");
    if (event_loop_init() < 0)
        return 1;
    if (notify_start() < 0)
        fprintf(stderr, "[coreinitd-main] sd_notify socket unavailable; Type=notify services run as Type=simple\n");

    if (cli.timer_fires > 0)
        timerd_exit_after_fires(cli.timer_fires);

    // Start services that are not activated by a socket or timer.
    // Socket- and timer-bound services are launched on demand by their activator.
    // Services are started in dependency order (After=/Before=), and anything they
    // Require=/Want= is pulled in even if it would otherwise be socket-activated.
    service_manager_set_registry(loaded_units, COREINITD_MAX_UNITS_CAPACITY,
                                 COREINITD_MAX_UNITS_CAPACITY + COREINITD_MAX_INSTANCES);
    reload_drop_in = cli.drop_in_dir;
    reload_target = cli.boot_target;
    reload_sockets = !cli.no_sockets;
    reload_timers = !cli.no_timers;
    control_set_reload_handler(reload_units);
    service_manager_set_exit_handler(event_loop_request_shutdown);
    Unit *start_roots[COREINITD_MAX_UNITS_CAPACITY];
    size_t root_count = 0;

    /* --target NAME, or a default.target file in the unit directory: boot only that closure.
     * Otherwise (legacy behaviour) every service that is not socket/timer-activated is a root. */
    Unit *boot_target = NULL;
    if (cli.boot_target) {
        boot_target = dependency_find(loaded_units, unit_count, cli.boot_target);
        if (!boot_target || boot_target->type != UNIT_TARGET) {
            fprintf(stderr, "[coreinitd-main] --target %s: no such target\n", cli.boot_target);
            return 1;
        }
    } else {
        Unit *def = dependency_find(loaded_units, unit_count, "default.target");
        if (def && !is_builtin_unit(def))
            boot_target = def;
    }
    if (boot_target) {
        fprintf(stderr, "[coreinitd-main] Booting to %s\n", boot_target->name);
        start_roots[root_count++] = boot_target;
    }

    for (size_t i = 0; !boot_target && i < unit_count; i++) {
        if (loaded_units[i].type != UNIT_SERVICE)
            continue;

        if (strstr(loaded_units[i].name, "@.service")) {
            fprintf(stderr, "[coreinitd] %s is a template; instances are created per connection\n", loaded_units[i].name);
            continue;
        }

        const Unit *activator = cli.no_sockets ? NULL : socket_for_service(&loaded_units[i]);
        if (activator) {
            fprintf(stderr, "[coreinitd] Deferring socket-activated service %s (activated by %s)\n",
                    loaded_units[i].name, activator->name);
            continue;
        }

        if (strlen(loaded_units[i].socket_unit) > 0) {
            fprintf(stderr, "[coreinitd] Deferring socket-activated service %s (Socket=%s)\n",
                    loaded_units[i].name, loaded_units[i].socket_unit);
            continue;
        }

        start_roots[root_count++] = &loaded_units[i];
    }
    if (!cli.no_services && root_count > 0)
        job_start(start_roots, root_count, NULL, NULL);

    // Initialize socket activation
    if (!cli.no_sockets)
        socket_activation_start(event, loaded_units, COREINITD_MAX_UNITS_CAPACITY);

    // Initialize timer activation (integrated into main event loop, not external process)
    if (!cli.no_timers)
        timerd_start(event, loaded_units, COREINITD_MAX_UNITS_CAPACITY);

    // Control socket for `coreinitd start|stop|restart|status|set-environment ...`.
    // Not fatal if it cannot be opened (e.g. another daemon owns the socket).
    if (!cli.no_control)
        control_start(event, loaded_units, unit_count, cli.control_socket);

    if (schedule_run_for_timeout(cli.run_for_sec) < 0)
        return 1;

    int ret = event_loop_run();

    //Stop, Teardown
    control_stop();
    service_manager_stop_all();
    notify_stop();
    timerd_stop(event);
    socket_activation_stop();
    logging_shutdown();
    event_loop_shutdown();

    fprintf(stderr, "[coreinitd-main] Stopped All & Shutdown.\n");
    return ret;
}
