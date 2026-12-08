#include "exec_hooks.h"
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

/* Run `command` through /bin/sh and wait up to the timeout. 0 on exit status 0. */
static int run_shell_command(const Unit *unit, const char *command) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("[exec_hooks] fork");
        return -1;
    }

    if (pid == 0) {
        apply_unit_environment(unit);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        perror("[exec_hooks] exec");
        _exit(127);
    }

    int status = 0;
    long waited_ms = 0;
    const long limit_ms = (long)EXEC_POST_TIMEOUT_SEC * 1000L;

    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;

        if (r < 0 && errno != EINTR) {
            perror("[exec_hooks] waitpid");
            return -1;
        }

        if (waited_ms >= limit_ms) {
            fprintf(stderr, "[exec_hooks] ExecStartPost timed out after %ds, killing PID %d\n",
                    EXEC_POST_TIMEOUT_SEC, (int)pid);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return -1;
        }

        sleep_ms(10);
        waited_ms += 10;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;

    if (WIFEXITED(status))
        fprintf(stderr, "[exec_hooks] ExecStartPost exited with status %d\n", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        fprintf(stderr, "[exec_hooks] ExecStartPost killed by signal %d\n", WTERMSIG(status));

    return -1;
}

int exec_run_start_post(const Unit *unit) {
    if (!unit)
        return 0;

    int failures = 0;
    size_t count = unit->exec_start_post.count;
    if (count > UNIT_LIST_MAX)
        count = UNIT_LIST_MAX;

    for (size_t i = 0; i < count; i++) {
        const char *raw = unit->exec_start_post.values[i];
        int ignore_failure = 0;

        while (isspace((unsigned char)*raw))
            raw++;

        for (; *raw && strchr("-@+!:", *raw); raw++) {
            if (*raw == '-')
                ignore_failure = 1;
        }

        if (!*raw)
            continue;

        char command[UNIT_VALUE_LEN * 4];
        if (expand_specifiers(raw, command, sizeof(command), unit->name) != 0) {
            fprintf(stderr, "[exec_hooks] Cannot expand specifiers in ExecStartPost of %s\n", unit->name);
            if (!ignore_failure)
                failures++;
            continue;
        }

        fprintf(stderr, "[exec_hooks] %s ExecStartPost: %s\n", unit->name, command);

        char storage[UNIT_VALUE_LEN * 4];
        char *argv[EXEC_MAX_WORDS];
        int argc = exec_split_words(command, storage, sizeof(storage), argv, EXEC_MAX_WORDS);

        int status = 0;
        int rc;
        if (argc > 0 && exec_try_builtin(argv, argc, &status))
            rc = status;
        else
            rc = run_shell_command(unit, command);

        if (rc != 0) {
            if (ignore_failure) {
                fprintf(stderr, "[exec_hooks] Ignoring failure of ExecStartPost (prefix '-')\n");
            } else {
                failures++;
            }
        }
    }

    return failures;
}
