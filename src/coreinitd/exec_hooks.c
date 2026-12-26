#include "exec_hooks.h"
#include "logging.h"
#include "spawn_env.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EXEC_MAX_WORDS 32

static int valid_env_name(const char *name, size_t len) {
    if (len == 0 || !(isalpha((unsigned char)name[0]) || name[0] == '_'))
        return 0;

    for (size_t i = 1; i < len; i++) {
        if (!(isalnum((unsigned char)name[i]) || name[i] == '_'))
            return 0;
    }

    return 1;
}

int manager_env_set(const char *assignment) {
    if (!assignment)
        return -1;

    const char *eq = strchr(assignment, '=');
    if (!eq || !valid_env_name(assignment, (size_t)(eq - assignment))) {
        fprintf(stderr, "[exec_hooks] set-environment: invalid assignment '%s'\n", assignment);
        return -1;
    }

    char name[128];
    size_t name_len = (size_t)(eq - assignment);
    if (name_len >= sizeof(name)) {
        fprintf(stderr, "[exec_hooks] set-environment: variable name too long\n");
        return -1;
    }

    memcpy(name, assignment, name_len);
    name[name_len] = '\0';

    if (setenv(name, eq + 1, 1) != 0) {
        perror("[exec_hooks] setenv");
        return -1;
    }

    fprintf(stderr, "[exec_hooks] Manager environment: set %s\n", name);
    return 0;
}

int manager_env_unset(const char *name) {
    if (!name)
        return -1;

    const char *eq = strchr(name, '=');
    size_t len = eq ? (size_t)(eq - name) : strlen(name);

    if (!valid_env_name(name, len)) {
        fprintf(stderr, "[exec_hooks] unset-environment: invalid name '%s'\n", name);
        return -1;
    }

    char buf[128];
    if (len >= sizeof(buf))
        return -1;

    memcpy(buf, name, len);
    buf[len] = '\0';

    if (unsetenv(buf) != 0) {
        perror("[exec_hooks] unsetenv");
        return -1;
    }

    fprintf(stderr, "[exec_hooks] Manager environment: unset %s\n", buf);
    return 0;
}

int exec_split_words(const char *line, char *storage, size_t storage_len,
                     char **argv, size_t argv_max) {
    if (!line || !storage || storage_len == 0 || !argv)
        return -1;

    size_t used = 0;
    size_t argc = 0;
    const char *s = line;

    while (*s) {
        while (isspace((unsigned char)*s))
            s++;
        if (!*s)
            break;

        if (argc >= argv_max)
            return -1;

        argv[argc++] = storage + used;

        char quote = 0;
        for (; *s; s++) {
            if (quote) {
                if (*s == quote) {
                    quote = 0;
                    continue;
                }
                if (*s == '\\' && (s[1] == quote || s[1] == '\\'))
                    s++;
            } else {
                if (*s == '"' || *s == '\'') {
                    quote = *s;
                    continue;
                }
                if (isspace((unsigned char)*s))
                    break;
            }

            if (used + 1 >= storage_len)
                return -1;
            storage[used++] = *s;
        }

        if (quote)
            return -1;

        if (used + 1 > storage_len)
            return -1;
        storage[used++] = '\0';
    }

    return (int)argc;
}

static const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int exec_try_builtin(char **argv, int argc, int *status) {
    if (!argv || argc < 1 || !status)
        return 0;

    if (strcmp(path_basename(argv[0]), "systemctl") != 0)
        return 0;

    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--user") == 0 || strcmp(a, "--system") == 0 ||
            strcmp(a, "--quiet") == 0 || strcmp(a, "-q") == 0 ||
            strcmp(a, "--no-block") == 0)
            continue;
        break;
    }

    if (i >= argc)
        return 0;

    const char *verb = argv[i++];
    int rc = 0;

    if (strcmp(verb, "set-environment") == 0) {
        if (i >= argc)
            rc = 1;
        for (; i < argc; i++) {
            if (manager_env_set(argv[i]) != 0)
                rc = 1;
        }
    } else if (strcmp(verb, "unset-environment") == 0) {
        if (i >= argc)
            rc = 1;
        for (; i < argc; i++) {
            if (manager_env_unset(argv[i]) != 0)
                rc = 1;
        }
    } else if (strcmp(verb, "import-environment") == 0) {
        /*
         * `systemctl import-environment` copies variables from the calling
         * client into the manager. Here the "client" is the manager's own
         * ExecStartPost helper, which already has the manager's environment,
         * so every named variable is by definition already present.
         */
        for (; i < argc; i++) {
            if (!getenv(argv[i])) {
                fprintf(stderr, "[exec_hooks] import-environment: %s is not set\n", argv[i]);
                rc = 1;
            }
        }
    } else {
        return 0;
    }

    *status = rc;
    return 1;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

const char *exec_parse_prefix(const char *raw, ExecPrefix *prefix) {
    ExecPrefix none = { 0, 0u };
    if (prefix)
        *prefix = none;
    if (!raw)
        return "";

    while (isspace((unsigned char)*raw))
        raw++;

    for (; *raw && strchr("-@+!:", *raw); raw++) {
        if (!prefix)
            continue;
        if (*raw == '-')
            prefix->ignore_failure = 1;
        else if (*raw == '+' || *raw == '!')
            prefix->flags |= EXEC_FLAG_PRIVILEGED;
        else if (*raw == ':')
            prefix->flags |= EXEC_FLAG_NO_EXPAND;
        else if (*raw == '@')
            prefix->flags |= EXEC_FLAG_ARGV0;
    }

    while (isspace((unsigned char)*raw))
        raw++;
    return raw;
}

int exec_command_is_direct(const char *command) {
    if (!command)
        return 0;

    const char *p = command;
    while (isspace((unsigned char)*p))
        p++;

    /* A leading NAME=value word is a shell environment assignment. */
    for (const char *w = p; *w && !isspace((unsigned char)*w); w++) {
        if (*w == '=')
            return 0;
        if (*w == '/' || *w == '\'' || *w == '"')
            break;
    }

    char quote = 0;
    for (; *p; p++) {
        if (quote == '\'') {
            if (*p == '\'')
                quote = 0;
            else if (*p == '\\')
                return 0;       /* the word splitter and sh disagree on backslashes; let sh decide */
            continue;
        }
        if (quote == '"') {
            if (*p == '"')
                quote = 0;
            else if (*p == '$' || *p == '`' || *p == '\\')
                return 0;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p;
            continue;
        }
        if (strchr(";&|<>()*?[]{}~#!$`\\\n", *p))
            return 0;
    }
    return quote == 0;
}

int exec_replace_process(const char *command) {
    return exec_replace_process_flags(command, 0);
}

int exec_replace_process_flags(const char *command, unsigned flags) {
    /* The manager blocks SIGCHLD/SIGINT/SIGTERM for its signalfd-style event loop, and a blocked
     * mask survives exec: without this a service would never see SIGTERM. */
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);

    if ((flags & (EXEC_FLAG_NO_EXPAND | EXEC_FLAG_ARGV0)) || exec_command_is_direct(command)) {
        char storage[UNIT_VALUE_LEN * 4];
        char *argv[EXEC_MAX_WORDS + 1];
        int argc = exec_split_words(command, storage, sizeof(storage), argv, EXEC_MAX_WORDS);
        if (argc > 0) {
            argv[argc] = NULL;
            if ((flags & EXEC_FLAG_ARGV0) && argc >= 2)
                execvp(argv[0], argv + 1);      /* @program argv0 args... */
            else
                execvp(argv[0], argv);
            int saved = errno;
            perror("[exec_hooks] exec");
            return saved;
        }
    }

    execl("/bin/sh", "sh", "-c", command, (char *)NULL);
    int saved = errno;
    perror("[exec_hooks] exec /bin/sh");
    return saved;
}

static void set_ctx_env(const ExecContext *ctx) {
    if (!ctx)
        return;
    if (ctx->main_pid > 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", (int)ctx->main_pid);
        setenv("MAINPID", buf, 1);
    }
    if (ctx->service_result)
        setenv("SERVICE_RESULT", ctx->service_result, 1);
    if (ctx->exit_code)
        setenv("EXIT_CODE", ctx->exit_code, 1);
    if (ctx->exit_status)
        setenv("EXIT_STATUS", ctx->exit_status, 1);
}

pid_t exec_spawn_command(const Unit *unit, const char *command, const ExecContext *ctx) {
    logging_prepare(unit);
    pid_t pid = fork();
    if (pid < 0) {
        perror("[exec_hooks] fork");
        return -1;
    }

    if (pid == 0) {
        setpgid(0, 0);               /* own group, so a timeout can kill helpers it spawned */
        apply_unit_environment(unit);
        if (apply_unit_stdio(unit) < 0)
            _exit(127);
        if (apply_unit_exec_context(unit, ctx ? ctx->exec_flags : 0) < 0)
            _exit(127);
        set_ctx_env(ctx);
        exec_replace_process_flags(command, ctx ? ctx->exec_flags : 0);
        _exit(127);
    }

    setpgid(pid, pid);
    return pid;
}

int exec_prepare_command(const Unit *unit, const char *raw, ExecPrefix *prefix, char *out, size_t out_len) {
    ExecPrefix local;
    const char *text = exec_parse_prefix(raw, prefix ? prefix : &local);
    if (!*text)
        return 1;
    if (expand_specifiers(text, out, out_len, unit->name) != 0)
        return -1;
    return 0;
}

int exec_try_builtin_command(const char *command, int *status) {
    char storage[UNIT_VALUE_LEN * 4];
    char *argv[EXEC_MAX_WORDS];
    int argc = exec_split_words(command, storage, sizeof(storage), argv, EXEC_MAX_WORDS);
    return argc > 0 && exec_try_builtin(argv, argc, status);
}

/* Run `command` through exec_spawn_command and wait up to timeout_sec. 0 on exit status 0. */
static int run_shell_command(const Unit *unit, const char *command, const char *label,
                             int timeout_sec, const ExecContext *ctx) {
    pid_t pid = exec_spawn_command(unit, command, ctx);
    if (pid < 0)
        return -1;

    int status = 0;
    long waited_ms = 0;
    const long limit_ms = (timeout_sec > 0 ? (long)timeout_sec : 1L) * 1000L;

    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;

        if (r < 0 && errno != EINTR) {
            perror("[exec_hooks] waitpid");
            return -1;
        }

        if (waited_ms >= limit_ms) {
            fprintf(stderr, "[exec_hooks] %s timed out after %ds, killing PID %d\n",
                    label, timeout_sec, (int)pid);
            if (kill(-pid, SIGKILL) < 0)
                kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            return -1;
        }

        sleep_ms(10);
        waited_ms += 10;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;

    if (WIFEXITED(status))
        fprintf(stderr, "[exec_hooks] %s exited with status %d\n", label, WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        fprintf(stderr, "[exec_hooks] %s killed by signal %d\n", label, WTERMSIG(status));

    return -1;
}

int exec_run_list(const Unit *unit, const UnitStringList *list, const char *label,
                  int timeout_sec, int stop_on_failure, const ExecContext *ctx) {
    if (!unit || !list || !label)
        return 0;

    int failures = 0;
    size_t count = list->count < UNIT_LIST_MAX ? list->count : UNIT_LIST_MAX;

    for (size_t i = 0; i < count; i++) {
        if (!memchr(list->values[i], '\0', UNIT_VALUE_LEN)) {
            fprintf(stderr, "[exec_hooks] Ignoring unterminated %s entry %zu of %s\n", label, i, unit->name);
            failures++;
            if (stop_on_failure)
                break;
            continue;
        }

        ExecPrefix prefix;
        const char *raw = exec_parse_prefix(list->values[i], &prefix);
        if (!*raw)
            continue;

        char command[UNIT_VALUE_LEN * 4];
        if (expand_specifiers(raw, command, sizeof(command), unit->name) != 0) {
            fprintf(stderr, "[exec_hooks] Cannot expand specifiers in %s of %s\n", label, unit->name);
            if (!prefix.ignore_failure) {
                failures++;
                if (stop_on_failure)
                    break;
            }
            continue;
        }

        fprintf(stderr, "[exec_hooks] %s %s: %s\n", unit->name, label, command);

        char storage[UNIT_VALUE_LEN * 4];
        char *argv[EXEC_MAX_WORDS];
        int argc = exec_split_words(command, storage, sizeof(storage), argv, EXEC_MAX_WORDS);

        int status = 0;
        int rc;
        if (argc > 0 && exec_try_builtin(argv, argc, &status))
            rc = status;
        else
        {
            ExecContext local = ctx ? *ctx : (ExecContext){ 0 };
            local.exec_flags = prefix.flags;
            rc = run_shell_command(unit, command, label, timeout_sec, &local);
        }

        if (rc != 0) {
            if (prefix.ignore_failure) {
                fprintf(stderr, "[exec_hooks] Ignoring failure of %s (prefix '-')\n", label);
            } else {
                failures++;
                if (stop_on_failure)
                    break;
            }
        }
    }

    return failures;
}

int exec_run_start_post(const Unit *unit) {
    if (!unit)
        return 0;
    return exec_run_list(unit, &unit->exec_start_post, "ExecStartPost", EXEC_POST_TIMEOUT_SEC, 0, NULL);
}
