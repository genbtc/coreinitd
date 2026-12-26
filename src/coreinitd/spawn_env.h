#ifndef COREINITD_SPAWN_ENV_H
#define COREINITD_SPAWN_ENV_H

#include <stddef.h>
#include "unit_loader.h"

/*
 * Expand systemd-style specifiers in `in` into `out`.
 *
 * Supported: %% (literal %), %h (home directory), %t (runtime directory:
 * $XDG_RUNTIME_DIR, else /run/user/UID, or /run for root), %n (unit file
 * name), %p (unit name without its type suffix), %u (user name), %U (UID).
 * Unknown specifiers and a trailing lone '%' are copied through unchanged.
 *
 * `unit_name` may be a path; only its last component is used.
 * Returns 0 on success, -1 if the result does not fit in `out_len` bytes or a
 * supported specifier cannot be resolved.
 */
int expand_specifiers(const char *in, char *out, size_t out_len, const char *unit_name);

/*
 * Apply the unit's Environment= entries to the current process with setenv().
 * Meant to be called in the forked child just before exec. Each entry may hold
 * several space-separated assignments; "double" or 'single' quotes group
 * values that contain spaces. Specifiers in values are expanded.
 *
 * Invalid assignments are reported on stderr and skipped; the rest are still
 * applied. Returns 0 if every assignment was applied, -1 otherwise.
 */
int apply_unit_environment(const Unit *unit);

/*
 * Wire the standard streams of a service child (StandardInput=, StandardOutput=,
 * StandardError=). Call in the forked child before exec. Only service units are affected.
 *
 *   StandardInput:  null (default) | socket | file:PATH
 *   StandardOutput: inherit (default: coreinitd's own) | null | socket | file:/append:/truncate:PATH
 *   StandardError:  same; inherit follows StandardOutput
 *
 * `socket` is the connection of an Accept=yes instance (see spawn_set_stdio_provider); with
 * StandardInput=socket an unset StandardOutput/StandardError default to it as well, which is
 * what inetd-style programs expect. journal/syslog/kmsg/tty values are not implemented and
 * fall back to inherit with a warning. Returns 0, or -1 (errno set) if a stream could not be set up.
 */
int apply_unit_stdio(const Unit *unit);

/* Base directory for a directory kind: 0 runtime, 1 state, 2 cache, 3 logs, 4 configuration. */
int exec_directory_base(int kind, char *out, size_t len);

/* Does the unit ask for a socket connection on its stdio? */
int unit_stdio_wants_socket(const Unit *unit);

/*
 * The launch context of a service child, applied after fork and before exec, in this order:
 * identity variables (HOME/USER/LOGNAME/SHELL for User=), RuntimeDirectory= & co. (created and
 * chowned while still root, $RUNTIME_DIRECTORY etc. set), EnvironmentFile= (overrides
 * Environment=), LimitNOFILE/CORE/NPROC, Nice=, OOMScoreAdjust=, UMask=, RootDirectory= (chroot),
 * SupplementaryGroups=/Group=/User= (needs root unless they name the current identity) and
 * WorkingDirectory=. Returns 0, or -1 with errno set and a message logged.
 * EXEC_FLAG_PRIVILEGED (command prefix '+' or '!') skips the user/group change.
 */
#define EXEC_FLAG_PRIVILEGED 0x1u   /* prefix + or !: keep root, skip User=/Group= */
#define EXEC_FLAG_NO_EXPAND  0x2u   /* prefix :  no shell, no variable substitution */
#define EXEC_FLAG_ARGV0      0x4u   /* prefix @  the word after the program is argv[0] */
int apply_unit_exec_context(const Unit *unit, unsigned flags);

/* Remove RuntimeDirectory= after the service stopped (see RuntimeDirectoryPreserve=). */
void exec_cleanup_runtime_directories(const Unit *unit, int restarting);


/* Registered by socket_activation: returns the client connection (fd) of an Accept=yes
 * instance, or -1 if the unit has none. */
typedef int (*SpawnStdioProvider)(const Unit *unit);
void spawn_set_stdio_provider(SpawnStdioProvider fn);
int spawn_connection_fd(const Unit *unit);

#endif
