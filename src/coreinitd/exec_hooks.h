#ifndef COREINITD_EXEC_HOOKS_H
#define COREINITD_EXEC_HOOKS_H

#include <stddef.h>
#include "unit_loader.h"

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
 * Run every ExecStartPost= command of `unit` in order, from the manager.
 *
 * Per command: leading `-` ignores failure; `@ + ! :` prefixes are accepted
 * and ignored; specifiers are expanded; Environment= of the unit applies;
 * builtin environment verbs run in-process; anything else runs via /bin/sh -c
 * and is waited on for at most EXEC_POST_TIMEOUT_SEC seconds, then killed.
 *
 * A failing command (without `-`) is logged. Unlike systemd it does not fail
 * the unit. Returns the number of commands that failed and were not ignored.
 */
#define EXEC_POST_TIMEOUT_SEC 10
int exec_run_start_post(const Unit *unit);

#endif
