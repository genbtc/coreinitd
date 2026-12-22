#ifndef COREINITD_EXEC_HOOKS_H
#define COREINITD_EXEC_HOOKS_H

#include <stddef.h>
#include <sys/types.h>
#include "unit_loader.h"
#include "spawn_env.h"

/*
 * Environment of the manager itself.
 *
 * coreinitd is meant to run as a per-user manager (not PID 1), so it plays the
 * role systemd --user plays for `systemctl --user set-environment`: variables
 * set here live in the manager process and are inherited by every process it
 * forks afterwards (services started later, socket-activated services,
 * ExecStartPost= helpers).
 *
 * It cannot change the environment of whatever started coreinitd (a login
 * shell, a display manager); that is a property of the OS process model.
 */

/* Set one NAME=VALUE assignment in the manager environment. 0 on success. */
int manager_env_set(const char *assignment);

/* Remove NAME (an optional =VALUE suffix is ignored). 0 on success. */
int manager_env_unset(const char *name);

/*
 * Split `line` into words, honouring "double" and 'single' quotes and
 * backslash escapes of the quote character or backslash inside quotes.
 * Words are copied into `storage` (NUL separated); `argv` receives pointers
 * into it. Returns the word count, or -1 on an unterminated quote, overflow
 * of `storage`, or more than `argv_max` words.
 */
int exec_split_words(const char *line, char *storage, size_t storage_len,
                     char **argv, size_t argv_max);

/*
 * Handle `systemctl [--user|--system|-q|--quiet|--no-block] VERB ARGS...`
 * inside the manager when VERB is set-environment, unset-environment or
 * import-environment. This is the only way such a command can reach the
 * manager's own environment: run as a child process it would change nothing.
 *
 * `argv`/`argc` is the already-split command. Returns:
 *   1  handled (the command is complete; *status is 0 or 1)
 *   0  not a builtin, caller should execute it normally
 */
int exec_try_builtin(char **argv, int argc, int *status);

/*
 * Can `command` be executed directly (execvp of its words) instead of through /bin/sh -c?
 * True when it only uses plain words and quotes: nothing the shell would interpret (`$`, backticks,
 * backslashes outside single quotes, ; & | < > ( ) * ? [ ] { } ~ # !) outside single quotes, and no
 * leading VAR=value assignment. Running such commands directly (as systemd does) makes the PID
 * coreinitd tracks - and passes as $MAINPID - the service itself rather than a wrapper shell.
 */
int exec_command_is_direct(const char *command);

/*
 * Replace the current process with `command`: directly when exec_command_is_direct(), otherwise
 * via /bin/sh -c. Only returns (after logging) if the exec failed, with the errno of the failure;
 * callers then _exit(127).
 */
int exec_replace_process(const char *command);

/*
 * Command prefixes of an Exec*= line, as in systemd.exec(5): any mix of `-` `@` `+` `!` `:`
 * in front of the command.
 *   -  a failure is ignored
 *   @  the word after the program is passed as argv[0] (`@/bin/sleep mysleep 10`)
 *   +  run with full privileges: User=/Group= are not applied to this command
 *   !  like + (no ambient-capability / sandbox distinction here yet)
 *   :  no variable substitution: the words are executed directly, `$` stays literal
 */
typedef struct {
    int ignore_failure;       /* '-' */
    unsigned flags;           /* EXEC_FLAG_* from '@' '+' '!' ':' */
} ExecPrefix;

/* Like exec_replace_process() with the EXEC_FLAG_ARGV0 / EXEC_FLAG_NO_EXPAND behaviour. */
int exec_replace_process_flags(const char *command, unsigned flags);

/* Parse the prefixes of `raw`; returns a pointer to the command text after them. */
const char *exec_parse_prefix(const char *raw, ExecPrefix *prefix);

/* Extra environment for commands run by exec_run_list(); NULL/0 members are not set. */
typedef struct {
    pid_t main_pid;             /* $MAINPID (ExecStop=, ExecStopPost=, ExecReload=) */
    const char *service_result; /* $SERVICE_RESULT: success, exit-code, signal */
    const char *exit_code;      /* $EXIT_CODE: exited, killed */
    const char *exit_status;    /* $EXIT_STATUS: exit code or signal name/number */
    unsigned exec_flags;        /* EXEC_FLAG_* of the command being run (set per command by the runners) */
} ExecContext;

/*
 * Prepare one Exec*= entry for running: validate it, parse prefixes and expand specifiers into
 * `out`. Returns 0 and fills `prefix`/`out`; returns 1 if the entry is empty (nothing to run) and
 * -1 if it is invalid (unterminated, or specifiers cannot be expanded).
 */
int exec_prepare_command(const Unit *unit, const char *raw, ExecPrefix *prefix, char *out, size_t out_len);

/*
 * Run a prepared command if it is one of the in-daemon builtins (`systemctl ...-environment`).
 * Returns 1 and sets *status when it was handled, 0 if it must be executed as a process.
 */
int exec_try_builtin_command(const char *command, int *status);

/*
 * Fork a child that runs `command` (see exec_replace_process) in its own process group with the
 * unit's Environment= and `ctx` applied. Returns the child PID, or -1.
 */
pid_t exec_spawn_command(const Unit *unit, const char *command, const ExecContext *ctx);

/*
 * Run the commands in `list` one after another from the manager (this blocks the event loop
 * while they run, bounded by `timeout_sec` per command).
 *
 * Per command: prefixes are parsed (see ExecPrefix), specifiers are expanded, the unit's
 * Environment= and `ctx` apply, builtin `systemctl ...-environment` verbs run in-process and
 * anything else runs via /bin/sh -c in its own process group, which is killed on timeout.
 * `label` (for example "ExecStartPre") is used in log lines.
 *
 * Returns the number of commands that failed and were not ignored by '-'. With
 * `stop_on_failure` the sequence ends at the first such failure.
 */
int exec_run_list(const Unit *unit, const UnitStringList *list, const char *label,
                  int timeout_sec, int stop_on_failure, const ExecContext *ctx);

/* ExecStartPost= with the historical 10 second per-command limit (or TimeoutStartSec=). */
#define EXEC_POST_TIMEOUT_SEC 10
int exec_run_start_post(const Unit *unit);

#endif
