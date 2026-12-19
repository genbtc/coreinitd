#include "spawn_env.h"
#include <ctype.h>
#include <strings.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static const char *base_name(const char *name) {
    const char *slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

static int append(char *out, size_t out_len, size_t *pos, const char *s, size_t n) {
    if (*pos + n >= out_len)
        return -1;

    memcpy(out + *pos, s, n);
    *pos += n;
    out[*pos] = '\0';
    return 0;
}

static const char *home_dir(void) {
    const char *home = getenv("HOME");
    if (home && home[0])
        return home;

    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0])
        return pw->pw_dir;

    return NULL;
}

static const char *runtime_dir(char *buf, size_t len) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (dir && dir[0])
        return dir;

    if (getuid() == 0)
        return "/run";

    snprintf(buf, len, "/run/user/%u", (unsigned)getuid());
    return buf;
}

int expand_specifiers(const char *in, char *out, size_t out_len, const char *unit_name) {
    if (!in || !out || out_len == 0)
        return -1;

    out[0] = '\0';

    size_t pos = 0;
    char tmp[64];
    const char *name = unit_name ? base_name(unit_name) : "";

    for (const char *p = in; *p; p++) {
        if (*p != '%' || p[1] == '\0') {
            if (append(out, out_len, &pos, p, 1) != 0)
                return -1;
            continue;
        }

        p++;

        const char *rep = NULL;
        size_t rep_len = 0;

        switch (*p) {
        case '%':
            rep = "%";
            break;
        case 'h':
            rep = home_dir();
            break;
        case 't':
            rep = runtime_dir(tmp, sizeof(tmp));
            break;
        case 'n':
            rep = name;
            break;
        case 'p': {
            /* prefix: "foo" for foo.service and foo@bar.service */
            const char *at = strchr(name, '@');
            const char *dot = strrchr(name, '.');
            rep = name;
            rep_len = at ? (size_t)(at - name) : dot ? (size_t)(dot - name) : strlen(name);
            break;
        }
        case 'i':
        case 'I': {
            /* instance: "bar" for foo@bar.service, empty otherwise */
            const char *at = strchr(name, '@');
            const char *dot = strrchr(name, '.');
            rep = at ? at + 1 : "";
            rep_len = at ? (dot && dot > at ? (size_t)(dot - at - 1) : strlen(at + 1)) : 0;
            break;
        }
        case 'U':
            snprintf(tmp, sizeof(tmp), "%u", (unsigned)getuid());
            rep = tmp;
            break;
        case 'u': {
            struct passwd *pw = getpwuid(getuid());
            rep = pw ? pw->pw_name : NULL;
            break;
        }
        default: {
            /* Unknown specifier: keep it as written. */
            char raw[2] = { '%', *p };
            if (append(out, out_len, &pos, raw, sizeof(raw)) != 0)
                return -1;
            continue;
        }
        }

        if (!rep) {
            fprintf(stderr, "[spawn_env] Cannot resolve specifier %%%c\n", *p);
            return -1;
        }

        if (rep_len == 0 && *p != 'p')
            rep_len = strlen(rep);

        if (append(out, out_len, &pos, rep, rep_len) != 0)
            return -1;
    }

    return 0;
}

static int valid_env_name(const char *name, size_t len) {
    if (len == 0 || !(isalpha((unsigned char)name[0]) || name[0] == '_'))
        return 0;

    for (size_t i = 1; i < len; i++) {
        if (!(isalnum((unsigned char)name[i]) || name[i] == '_'))
            return 0;
    }

    return 1;
}

int apply_unit_environment(const Unit *unit) {
    if (!unit)
        return -1;

    int rc = 0;
    size_t count = unit->environment.count;
    if (count > UNIT_LIST_MAX)
        count = UNIT_LIST_MAX;

    for (size_t i = 0; i < count; i++) {
        const char *s = unit->environment.values[i];

        if (!memchr(s, '\0', UNIT_VALUE_LEN)) {
            fprintf(stderr, "[spawn_env] Ignoring unterminated Environment= entry %zu\n", i);
            rc = -1;
            continue;
        }

        while (*s) {
            while (isspace((unsigned char)*s))
                s++;
            if (!*s)
                break;

            char token[UNIT_VALUE_LEN];
            size_t t = 0;
            int overflow = 0;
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

                if (t + 1 >= sizeof(token)) {
                    overflow = 1;
                    continue;
                }
                token[t++] = *s;
            }
            token[t] = '\0';

            if (quote || overflow) {
                fprintf(stderr, "[spawn_env] Skipping Environment= assignment (%s)\n",
                        quote ? "unterminated quote" : "too long");
                rc = -1;
                continue;
            }

            char *eq = strchr(token, '=');
            if (!eq || !valid_env_name(token, (size_t)(eq - token))) {
                fprintf(stderr, "[spawn_env] Skipping invalid Environment= assignment '%s'\n", token);
                rc = -1;
                continue;
            }

            *eq = '\0';

            char value[UNIT_VALUE_LEN * 2];
            if (expand_specifiers(eq + 1, value, sizeof(value), unit->name) != 0) {
                fprintf(stderr, "[spawn_env] Cannot expand value of %s\n", token);
                rc = -1;
                continue;
            }

            if (setenv(token, value, 1) != 0) {
                perror("[spawn_env] setenv");
                rc = -1;
            }
        }
    }

    return rc;
}

/* ---- StandardInput= / StandardOutput= / StandardError= ---------------------------------- */

#include <fcntl.h>
#include <errno.h>

static SpawnStdioProvider stdio_provider = NULL;

void spawn_set_stdio_provider(SpawnStdioProvider fn) {
    stdio_provider = fn;
}

int spawn_connection_fd(const Unit *unit) {
    return stdio_provider ? stdio_provider(unit) : -1;
}

int unit_stdio_wants_socket(const Unit *unit) {
    return unit && unit->type == UNIT_SERVICE &&
           (strcasecmp(unit->standard_input, "socket") == 0 || strcasecmp(unit->standard_output, "socket") == 0 ||
            strcasecmp(unit->standard_error, "socket") == 0);
}

/* Make `fd` the stream `target`; consumes fd if `close_src`. */
static int place_fd(int fd, int target, int close_src) {
    if (fd == target) {
        int fl = fcntl(fd, F_GETFD);
        return fl >= 0 && fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC) == 0 ? 0 : -1;
    }
    int rc = dup2(fd, target) < 0 ? -1 : 0;
    int saved = errno;
    if (close_src && fd > 2)
        close(fd);
    errno = saved;
    return rc;
}

static int open_stdio_path(const Unit *unit, const char *spec, int flags, int *fd) {
    char path[UNIT_VALUE_LEN];
    if (expand_specifiers(spec, path, sizeof(path), unit->name) != 0 || path[0] != '/') {
        fprintf(stderr, "[spawn_env] %s: stdio path \"%s\" must be absolute\n", unit->name, spec);
        errno = EINVAL;
        return -1;
    }
    *fd = open(path, flags | O_CLOEXEC, 0644);
    if (*fd < 0) {
        fprintf(stderr, "[spawn_env] %s: cannot open %s: %s\n", unit->name, path, strerror(errno));
        return -1;
    }
    return 0;
}

/* Open the stream described by `spec`; *redirected = 1 if it differs from coreinitd's own. */
static int open_stdio_target(const Unit *unit, const char *spec, int is_input, int conn, int *fd, int *owned,
                             int *redirected) {
    *owned = 1;
    *redirected = 1;
    if (!spec[0] || strcasecmp(spec, "inherit") == 0) {
        if (is_input) {
            *fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            return *fd < 0 ? -1 : 0;
        }
        *owned = 0;
        *redirected = 0;
        *fd = -1;
        return 0;
    }
    if (strcasecmp(spec, "null") == 0) {
        *fd = open("/dev/null", is_input ? O_RDONLY | O_CLOEXEC : O_WRONLY | O_CLOEXEC);
        return *fd < 0 ? -1 : 0;
    }
    if (strcasecmp(spec, "socket") == 0) {
        if (conn >= 0) {
            *fd = conn;
            *owned = 0;
            return 0;
        }
        fprintf(stderr, "[spawn_env] %s: no Accept=yes connection for \"socket\"; using /dev/null\n", unit->name);
        *fd = open("/dev/null", is_input ? O_RDONLY | O_CLOEXEC : O_WRONLY | O_CLOEXEC);
        return *fd < 0 ? -1 : 0;
    }
    if (is_input && strncasecmp(spec, "file:", 5) == 0)
        return open_stdio_path(unit, spec + 5, O_RDONLY, fd);
    if (!is_input && strncasecmp(spec, "file:", 5) == 0)
        return open_stdio_path(unit, spec + 5, O_WRONLY | O_CREAT | O_TRUNC, fd);
    if (!is_input && strncasecmp(spec, "truncate:", 9) == 0)
        return open_stdio_path(unit, spec + 9, O_WRONLY | O_CREAT | O_TRUNC, fd);
    if (!is_input && strncasecmp(spec, "append:", 7) == 0)
        return open_stdio_path(unit, spec + 7, O_WRONLY | O_CREAT | O_APPEND, fd);

    fprintf(stderr, "[spawn_env] %s: %s=%s is not implemented; %s\n", unit->name,
            is_input ? "StandardInput" : "StandardOutput/StandardError", spec,
            is_input ? "using /dev/null" : "inheriting coreinitd's output");
    if (is_input) {
        *fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        return *fd < 0 ? -1 : 0;
    }
    *owned = 0;
    *redirected = 0;
    *fd = -1;
    return 0;
}

int apply_unit_stdio(const Unit *unit) {
    if (!unit || unit->type != UNIT_SERVICE)
        return 0;

    int conn = spawn_connection_fd(unit);
    if (conn >= 0 && conn <= 2) {                 /* keep it clear of the streams we are about to replace */
        int moved = fcntl(conn, F_DUPFD_CLOEXEC, 3);
        if (moved < 0)
            return -1;
        conn = moved;
    }

    int stdin_socket = strcasecmp(unit->standard_input, "socket") == 0;
    const char *out_spec = unit->standard_output;
    const char *err_spec = unit->standard_error;
    if (stdin_socket) {                           /* inetd style: the connection carries the output too */
        if (!out_spec[0] || strcasecmp(out_spec, "inherit") == 0)
            out_spec = "socket";
        if (!err_spec[0] || strcasecmp(err_spec, "inherit") == 0)
            err_spec = "socket";
    }

    int fd, owned, redirected;

    if (open_stdio_target(unit, unit->standard_input, 1, conn, &fd, &owned, &redirected) < 0)
        return -1;
    if (place_fd(fd, STDIN_FILENO, owned) < 0)
        return -1;

    int out_redirected = 0;
    if (open_stdio_target(unit, out_spec, 0, conn, &fd, &owned, &redirected) < 0)
        return -1;
    if (redirected) {
        if (place_fd(fd, STDOUT_FILENO, owned) < 0)
            return -1;
        out_redirected = 1;
    }

    if (!err_spec[0] || strcasecmp(err_spec, "inherit") == 0) {
        if (out_redirected && dup2(STDOUT_FILENO, STDERR_FILENO) < 0)      /* stderr follows stdout */
            return -1;
        return 0;
    }
    if (open_stdio_target(unit, err_spec, 0, conn, &fd, &owned, &redirected) < 0)
        return -1;
    if (redirected && place_fd(fd, STDERR_FILENO, owned) < 0)
        return -1;
    return 0;
}
