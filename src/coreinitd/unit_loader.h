#ifndef COREINITD_UNIT_LOADER_H
#define COREINITD_UNIT_LOADER_H

#include <stddef.h>

#define UNIT_VALUE_LEN 512
#define UNIT_LINE_MAX 4096   /* longest logical line in a unit file */
#define UNIT_LIST_MAX 16

typedef enum {
    UNIT_SERVICE,
    UNIT_SOCKET,
    UNIT_TIMER,
    UNIT_TARGET,
    UNIT_UNKNOWN
} UnitType;

typedef enum {
    UNIT_SECTION_NONE,
    UNIT_SECTION_UNIT,
    UNIT_SECTION_SERVICE,
    UNIT_SECTION_SOCKET,
    UNIT_SECTION_INSTALL,
    UNIT_SECTION_TIMER,
    UNIT_SECTION_UNKNOWN
} UnitSection;

typedef struct {
    char values[UNIT_LIST_MAX][UNIT_VALUE_LEN];
    size_t count;
} UnitStringList;

typedef struct {
    UnitType type;
    UnitSection last_section;
    char name[128];
    char description[256];

    // [Unit] metadata and ordering/dependency verbs
    UnitStringList after;
    UnitStringList documentation;
    UnitStringList part_of;
    UnitStringList requires;
    UnitStringList wants;
    UnitStringList before;
    int start_limit_burst;
    UnitStringList binds_to;                /* BindsTo=: like Requires=, and stop when the target stops */
    UnitStringList requisite;               /* Requisite=: must already be active, not pulled in */
    UnitStringList conflicts;               /* Conflicts=: starting one stops the other */
    UnitStringList on_failure;              /* OnFailure=: units started when this one fails */
    UnitStringList conditions;              /* "ConditionXxx=[|!]value": unmet -> start skipped */
    UnitStringList asserts;                 /* "AssertXxx=[|!]value": unmet -> start fails */
    int stop_when_unneeded;
    int refuse_manual_start;
    int refuse_manual_stop;
    char job_timeout_sec[32];
    char start_limit_action[16];            /* StartLimitAction=none|exit (others unsupported) */
    char start_limit_interval_sec[32];

    // [Service] verbs
    UnitStringList exec_start_pre;
    UnitStringList exec_stop;
    UnitStringList exec_stop_post;
    UnitStringList exec_reload;
    char exec_start[1024];
    UnitStringList exec_start_post;
    char notify_access[32];
    int sandbox;
    int sandbox_set;
    char type_name[32];
    int remain_after_exit;      /* RemainAfterExit= (Type=oneshot stays "active (exited)") */
    char pid_file[UNIT_VALUE_LEN];  /* PIDFile= (parsed; used by Type=forking, TODO) */
    char bus_name[128];
    UnitStringList environment;
    UnitStringList environment_file;        /* EnvironmentFile=[-]PATH (overrides Environment=) */
    UnitStringList exec_condition;          /* ExecCondition= (exit 1-254: skip the unit, 255/other: fail) */

    /* Launch context, applied in the forked child (see apply_unit_exec_context) */
    char user[64];                          /* User=  name or numeric uid */
    char group[64];                         /* Group= name or numeric gid */
    char supplementary_groups[256];         /* SupplementaryGroups=  space separated */
    char working_directory[UNIT_VALUE_LEN]; /* WorkingDirectory=[-]PATH or ~ */
    char root_directory[UNIT_VALUE_LEN];    /* RootDirectory= */
    char umask_value[16];                   /* UMask=  octal */
    char nice_value[16];                    /* Nice=  -20..19 */
    char oom_score_adjust[16];              /* OOMScoreAdjust=  -1000..1000 */
    char limit_nofile[40];                  /* LimitNOFILE=  N | infinity | SOFT:HARD */
    char limit_core[40];                    /* LimitCORE= */
    char limit_nproc[40];                   /* LimitNPROC= */
    /* RuntimeDirectory=, StateDirectory=, CacheDirectory=, LogsDirectory=, ConfigurationDirectory=
     * (space separated names relative to /run, /var/lib, /var/cache, /var/log, /etc) and their modes */
    char directories[5][UNIT_VALUE_LEN];
    char directory_modes[5][8];
    char runtime_directory_preserve[16];    /* RuntimeDirectoryPreserve=  no | yes | restart */
    UnitStringList ambient_capabilities;
    char kill_mode[32];
    char standard_input[UNIT_VALUE_LEN];    /* StandardInput=null|socket|file:PATH */
    char standard_output[UNIT_VALUE_LEN];   /* StandardOutput=inherit|null|socket|file:|append:|truncate: */
    char standard_error[UNIT_VALUE_LEN];    /* StandardError=  (same values; inherit = like StandardOutput) */
    char restart[32];
    UnitStringList restart_force_exit_status;
    char restart_sec[32];
    UnitStringList success_exit_status;
    UnitStringList restart_prevent_exit_status;
    char send_sigkill[8];                   /* SendSIGKILL=no: never escalate to SIGKILL */
    char timeout_start_sec[32];
    char timeout_stop_sec[32];
    char slice[128];
    int memory_deny_write_execute;
    int memory_deny_write_execute_set;
    int no_new_privileges;
    int no_new_privileges_set;
    /* sandboxing (sandbox.c) */
    int private_tmp, private_devices, private_network;
    int protect_kernel_tunables, protect_control_groups;
    char protect_system[16];        /* no|yes|full|strict */
    char protect_home[16];          /* no|yes|read-only|tmpfs */
    UnitStringList read_write_paths, read_only_paths, inaccessible_paths;
    UnitStringList capability_bounding_set;
    int capability_bounding_set_assigned;
    /* logging (logging.c) and stdin data */
    char watchdog_sec[32];          /* WatchdogSec= */
    char memory_max[32], memory_high[32], cpu_quota[16], cpu_weight[16], tasks_max[16];   /* cgroup limits */
    char syslog_identifier[64], syslog_level[16], syslog_facility[16], log_level_max[16];
    int syslog_level_prefix_no;     /* SyslogLevelPrefix=no */
    char tty_path[128];
    UnitStringList standard_input_text;   /* StandardInputText=: one line per assignment (unescaped) */
    UnitStringList standard_input_data;   /* StandardInputData=: base64 chunks */
    char system_call_architectures[64];

    // For Socket units
    char listen_stream[128];	// Unix path, TCP port, etc. (specifiers expanded at bind time)
    int accept;		// For Accept=yes|no
    int accept_set;
    int max_connections;        // MaxConnections= (Accept=yes); 0 = default (64)
    char directory_mode[16];
    char file_descriptor_name[64];
    char service[128];
    char socket_mode[16];
    /* Every Listen*= value in file order, tagged with its kind: "S:" stream, "D:" datagram,
     * "Q:" sequential packet, "F:" FIFO, "N:" netlink. listen_stream above holds the last ListenStream=. */
    UnitStringList listens;
    int backlog;                    /* Backlog= (0 = SOMAXCONN) */
    int keep_alive, no_delay, reuse_port, free_bind, transparent, pass_credentials;
    char bind_ipv6_only[16];        /* BindIPv6Only= default|both|ipv6-only */
    char socket_user[64], socket_group[64];
    int remove_on_stop;             /* RemoveOnStop=: remove FIFOs and Symlinks= when stopped */
    UnitStringList symlinks;        /* Symlinks=: extra names for the first path based listener */
    int max_connections_per_source; /* MaxConnectionsPerSource= (Accept=yes); 0 = no limit */

    // For Timer units
    char on_boot_sec[32];
    char on_active_sec[32];
    char timer_unit[128];
    UnitStringList on_calendar, on_active, on_boot, on_startup, on_unit_active, on_unit_inactive;
    int persistent;                 /* Persistent=yes */
    int remain_after_elapse_no;     /* RemainAfterElapse=no */
    int wake_system;                /* WakeSystem=yes (parsed; coreinitd cannot wake the system) */
    int fixed_random_delay;         /* FixedRandomDelay=yes */
    char accuracy_sec[32];          /* AccuracySec= (default 100ms) */
    char randomized_delay_sec[32];  /* RandomizedDelaySec= (default 0) */

    // [Install] verbs
    UnitStringList wanted_by;
    UnitStringList required_by;

    // Runtime state of a .target unit (targets have no process): 1 once a start job reached it.
    int target_active;

    // Template instances (name@inst.service): 0 = loaded from a file, 1 = created on demand,
    // 2 = created for an Accept=yes connection (owned by socket_activation)
    int instance;

	// Service->Socket Activation (if `.socket` is a reference to another unit)
    char socket_unit[128];     // Name of .socket unit linked from a .service
} Unit;

int load_unit(const char *path, Unit *out);

/* Add an implicit Wants= (strong == 0) or Requires= (strong != 0) entry, as read from a
 * <unit>.wants/ or <unit>.requires/ directory. Returns 0, or -1 when the list is full. */
int unit_add_dependency(Unit *unit, int strong, const char *name);

#endif
