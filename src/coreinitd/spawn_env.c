#define _GNU_SOURCE
#include "spawn_env.h"
#include "sandbox.h"
#include "logging.h"
#include <sys/mman.h>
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

/* StandardInput=data: StandardInputText= and StandardInputData= (base64) in an anonymous file. */
static int b64_value(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

static int open_stdin_data(const Unit *unit, int *fd) {
    int mfd = memfd_create("coreinitd-stdin", MFD_CLOEXEC);
    if (mfd < 0) {
        fprintf(stderr, "[spawn_env] %s: memfd_create: %s\n", unit->name, strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < unit->standard_input_text.count; i++) {
        const char *t = unit->standard_input_text.values[i];
        if (write(mfd, t, strlen(t)) < 0)
            goto fail;
    }
    for (size_t i = 0; i < unit->standard_input_data.count; i++) {
        const char *in = unit->standard_input_data.values[i];
        unsigned char out[UNIT_VALUE_LEN];
        size_t w = 0;
        unsigned acc = 0;
        int bits = 0;
        for (; *in && *in != '='; in++) {
            int v = b64_value((unsigned char)*in);
            if (v < 0)
                continue;
            acc = (acc << 6) | (unsigned)v;
            bits += 6;
            if (bits >= 8 && w < sizeof(out)) {
                bits -= 8;
                out[w++] = (unsigned char)((acc >> bits) & 0xff);
            }
        }
        if (write(mfd, out, w) < 0)
            goto fail;
    }
    if (lseek(mfd, 0, SEEK_SET) < 0)
        goto fail;
    *fd = mfd;
    return 0;
fail:
    fprintf(stderr, "[spawn_env] %s: StandardInput=data: %s\n", unit->name, strerror(errno));
    close(mfd);
    return -1;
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
    if (!is_input && logging_spec_is_capture(spec)) {
        int w = logging_child_fd(unit);
        if (w >= 0) {
            *fd = w;
            *owned = 0;                               /* the capture pipe stays open for the next start */
            return 0;
        }
        fprintf(stderr, "[spawn_env] %s: no capture pipe for %s=; inheriting coreinitd's output\n", unit->name, spec);
        *owned = 0;
        *redirected = 0;
        *fd = -1;
        return 0;
    }
    if (strcasecmp(spec, "tty") == 0) {
        const char *tty = unit->tty_path[0] ? unit->tty_path : "/dev/console";
        *fd = open(tty, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (*fd < 0)
            fprintf(stderr, "[spawn_env] %s: cannot open %s: %s\n", unit->name, tty, strerror(errno));
        return *fd < 0 ? -1 : 0;
    }
    if (is_input && strcasecmp(spec, "data") == 0)
        return open_stdin_data(unit, fd);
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

/* ---- launch context: User=, Group=, WorkingDirectory=, EnvironmentFile=, limits, directories ---- */

#include <pwd.h>
#include <grp.h>
#include <ftw.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/time.h>

#define EXEC_FAIL(unit, ...) do { fprintf(stderr, "[spawn_env] %s: ", (unit)->name); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

/* Name of the environment variable for each directory kind, and the system / user bases. */
static const char *const dir_env_names[5] = {
    "RUNTIME_DIRECTORY", "STATE_DIRECTORY", "CACHE_DIRECTORY", "LOGS_DIRECTORY", "CONFIGURATION_DIRECTORY"
};
static const char *const unit_directory_kinds[5] = { "Runtime", "State", "Cache", "Logs", "Configuration" };
static const char *const dir_system_bases[5] = { "/run", "/var/lib", "/var/cache", "/var/log", "/etc" };

/* Base directory of a kind: system locations for root, XDG locations otherwise. COREINITD_DIR_PREFIX
 * (tests, containers) relocates the system locations under that prefix. Returns 0 or -1. */
int exec_directory_base(int kind, char *out, size_t len) {
    const char *prefix = getenv("COREINITD_DIR_PREFIX");
    if (prefix && *prefix)
        return snprintf(out, len, "%s%s", prefix, dir_system_bases[kind]) < (int)len ? 0 : -1;
    if (geteuid() == 0)
        return snprintf(out, len, "%s", dir_system_bases[kind]) < (int)len ? 0 : -1;

    const char *home = getenv("HOME");
    const char *x;
    int n = -1;
    switch (kind) {
    case 0:  x = getenv("XDG_RUNTIME_DIR"); n = x && *x ? snprintf(out, len, "%s", x) : -1; break;
    case 1:  x = getenv("XDG_STATE_HOME");  n = x && *x ? snprintf(out, len, "%s", x) : (home ? snprintf(out, len, "%s/.local/state", home) : -1); break;
    case 2:  x = getenv("XDG_CACHE_HOME");  n = x && *x ? snprintf(out, len, "%s", x) : (home ? snprintf(out, len, "%s/.cache", home) : -1); break;
    case 3:  x = getenv("XDG_STATE_HOME");  n = x && *x ? snprintf(out, len, "%s/log", x) : (home ? snprintf(out, len, "%s/.local/state/log", home) : -1); break;
    default: x = getenv("XDG_CONFIG_HOME"); n = x && *x ? snprintf(out, len, "%s", x) : (home ? snprintf(out, len, "%s/.config", home) : -1); break;
    }
    return n >= 0 && (size_t)n < len ? 0 : -1;
}

static int valid_directory_name(const char *name) {
    if (!*name || name[0] == '/')
        return 0;
    for (const char *p = name; *p; ) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
            return 0;
        p = e ? e + 1 : p + n;
    }
    return 1;
}

/* Next space separated word of *list (copied into out); returns 0 at the end. */
static int next_word(const char **list, char *out, size_t len) {
    const char *p = *list;
    while (*p == ' ')
        p++;
    if (!*p)
        return 0;
    size_t n = 0;
    while (p[n] && p[n] != ' ')
        n++;
    if (n >= len)
        n = len - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    *list = p + n;
    return 1;
}

static int mkdir_p(const char *path, mode_t final_mode) {
    char buf[UNIT_VALUE_LEN + 64];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf))
        return -1;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buf, 0755) < 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(buf, final_mode) < 0 && errno != EEXIST)
        return -1;
    return chmod(buf, final_mode);
}

static int parse_mode(const char *s, mode_t *mode) {
    if (!*s) {
        *mode = 0755;
        return 0;
    }
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 8);
    if (errno || *end || end == s || v > 07777)
        return -1;
    *mode = (mode_t)v;
    return 0;
}

/* Resolved User=/Group=/SupplementaryGroups= */
typedef struct {
    int have_uid, have_gid;
    uid_t uid;
    gid_t gid;
    char name[64];
    char home[UNIT_VALUE_LEN];
    char shell[128];
    gid_t groups[64];
    int ngroups;
    int set_groups;
} Identity;

static int parse_id(const char *s, unsigned long *out) {
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || end == s)
        return 0;
    *out = v;
    return 1;
}

static int resolve_identity(const Unit *unit, Identity *id) {
    memset(id, 0, sizeof(*id));
    struct passwd *pw = NULL;
    unsigned long n;

    if (unit->user[0]) {
        pw = parse_id(unit->user, &n) ? getpwuid((uid_t)n) : getpwnam(unit->user);
        if (!pw) {
            if (parse_id(unit->user, &n)) {          /* numeric uid without a passwd entry is fine */
                id->have_uid = 1;
                id->uid = (uid_t)n;
                id->gid = (gid_t)n;
                id->have_gid = !unit->group[0];
            } else {
                EXEC_FAIL(unit, "User=%s does not exist", unit->user);
                errno = ENOENT;
                return -1;
            }
        } else {
            id->have_uid = 1;
            id->uid = pw->pw_uid;
            id->gid = pw->pw_gid;
            id->have_gid = 1;
            snprintf(id->name, sizeof(id->name), "%s", pw->pw_name);
            snprintf(id->home, sizeof(id->home), "%s", pw->pw_dir);
            snprintf(id->shell, sizeof(id->shell), "%s", pw->pw_shell);
        }
    }
    if (unit->group[0]) {
        struct group *gr = parse_id(unit->group, &n) ? NULL : getgrnam(unit->group);
        if (parse_id(unit->group, &n)) {
            id->gid = (gid_t)n;
        } else if (gr) {
            id->gid = gr->gr_gid;
        } else {
            EXEC_FAIL(unit, "Group=%s does not exist", unit->group);
            errno = ENOENT;
            return -1;
        }
        id->have_gid = 1;
    }

    /* the user's own groups (initgroups) plus SupplementaryGroups= */
    if (id->have_uid && id->name[0]) {
        int cnt = (int)(sizeof(id->groups) / sizeof(id->groups[0]));
        if (getgrouplist(id->name, id->gid, id->groups, &cnt) < 0)
            cnt = 0;
        id->ngroups = cnt;
        id->set_groups = 1;
    }
    const char *list = unit->supplementary_groups;
    char word[64];
    while (next_word(&list, word, sizeof(word))) {
        gid_t g;
        struct group *gr = parse_id(word, &n) ? NULL : getgrnam(word);
        if (parse_id(word, &n))
            g = (gid_t)n;
        else if (gr)
            g = gr->gr_gid;
        else {
            EXEC_FAIL(unit, "SupplementaryGroups=%s does not exist", word);
            errno = ENOENT;
            return -1;
        }
        if (id->ngroups < (int)(sizeof(id->groups) / sizeof(id->groups[0])))
            id->groups[id->ngroups++] = g;
        id->set_groups = 1;
    }
    return 0;
}

static int unit_env_defines(const Unit *unit, const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < unit->environment.count && i < UNIT_LIST_MAX; i++)
        for (const char *p = unit->environment.values[i]; p && *p; p++)
            if ((p == unit->environment.values[i] || isspace((unsigned char)p[-1]) || p[-1] == '"' || p[-1] == '\'') &&
                strncmp(p, name, n) == 0 && p[n] == '=')
                return 1;
    return 0;
}

static int valid_name(const char *s, size_t n) {
    if (n == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_'))
        return 0;
    for (size_t i = 1; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
            return 0;
    return 1;
}

/* EnvironmentFile=[-]PATH: KEY=VALUE lines, # and ; comments, "double" / 'single' quoted values. */
static int load_environment_file(const Unit *unit, const char *spec) {
    int optional = 0;
    while (isspace((unsigned char)*spec))
        spec++;
    if (*spec == '-') {
        optional = 1;
        spec++;
    }
    char path[UNIT_VALUE_LEN];
    if (expand_specifiers(spec, path, sizeof(path), unit->name) != 0 || path[0] != '/') {
        EXEC_FAIL(unit, "EnvironmentFile=%s must be an absolute path", spec);
        errno = EINVAL;
        return -1;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        if (optional && errno == ENOENT)
            return 0;
        EXEC_FAIL(unit, "cannot read EnvironmentFile %s: %s", path, strerror(errno));
        return -1;
    }

    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (isspace((unsigned char)*p))
            p++;
        if (!*p || *p == '#' || *p == ';')
            continue;
        char *eq = strchr(p, '=');
        if (!eq || !valid_name(p, (size_t)(eq - p))) {
            /* tolerate trailing spaces in the name: "KEY = value" is not valid in systemd either */
            continue;
        }
        *eq = '\0';
        char *val = eq + 1;
        size_t vl = strlen(val);
        while (vl > 0 && isspace((unsigned char)val[vl - 1]))
            val[--vl] = '\0';
        if (vl >= 2 && (val[0] == '"' || val[0] == '\'') && val[vl - 1] == val[0]) {
            val[vl - 1] = '\0';
            val++;
        }
        setenv(p, val, 1);
    }
    fclose(f);
    return 0;
}

static int set_limit(const Unit *unit, const char *what, int resource, const char *spec) {
    if (!*spec)
        return 0;
    struct rlimit rl;
    if (getrlimit(resource, &rl) < 0)
        return -1;
    const char *colon = strchr(spec, ':');
    char soft_s[40], hard_s[40];
    snprintf(soft_s, sizeof(soft_s), "%.*s", colon ? (int)(colon - spec) : 39, spec);
    snprintf(hard_s, sizeof(hard_s), "%s", colon ? colon + 1 : soft_s);
    rlim_t vals[2];
    const char *strs[2] = { soft_s, hard_s };
    for (int i = 0; i < 2; i++) {
        if (strcasecmp(strs[i], "infinity") == 0) {
            vals[i] = RLIM_INFINITY;
        } else {
            char *end;
            errno = 0;
            unsigned long long v = strtoull(strs[i], &end, 10);
            if (errno || *end || end == strs[i]) {
                EXEC_FAIL(unit, "%s=%s is not a number", what, spec);
                errno = EINVAL;
                return -1;
            }
            vals[i] = (rlim_t)v;
        }
    }
    rl.rlim_cur = vals[0];
    rl.rlim_max = vals[1];
    if (setrlimit(resource, &rl) < 0) {
        EXEC_FAIL(unit, "%s=%s: %s", what, spec, strerror(errno));
        return -1;
    }
    return 0;
}

static int setup_directories(const Unit *unit, const Identity *id) {
    for (int k = 0; k < 5; k++) {
        if (!unit->directories[k][0])
            continue;
        char base[UNIT_VALUE_LEN];
        if (exec_directory_base(k, base, sizeof(base)) < 0) {
            EXEC_FAIL(unit, "no base directory for %sDirectory= (is XDG_RUNTIME_DIR/HOME set?)", unit_directory_kinds[k]);
            errno = ENOENT;
            return -1;
        }
        mode_t mode;
        if (parse_mode(unit->directory_modes[k], &mode) < 0) {
            EXEC_FAIL(unit, "%sDirectoryMode=%s is not an octal mode", unit_directory_kinds[k], unit->directory_modes[k]);
            errno = EINVAL;
            return -1;
        }
        char all[UNIT_VALUE_LEN * 2] = "";
        const char *list = unit->directories[k];
        char name[UNIT_VALUE_LEN];
        while (next_word(&list, name, sizeof(name))) {
            if (!valid_directory_name(name)) {
                EXEC_FAIL(unit, "%sDirectory=%s must be a relative path without . or ..", unit_directory_kinds[k], name);
                errno = EINVAL;
                return -1;
            }
            char path[UNIT_VALUE_LEN * 2];
            if (snprintf(path, sizeof(path), "%s/%s", base, name) >= (int)sizeof(path)) {
                errno = ENAMETOOLONG;
                return -1;
            }
            if (mkdir_p(path, mode) < 0) {
                EXEC_FAIL(unit, "cannot create %s: %s", path, strerror(errno));
                return -1;
            }
            if (id->have_uid && geteuid() == 0 &&
                chown(path, id->uid, id->have_gid ? id->gid : (gid_t)-1) < 0) {
                EXEC_FAIL(unit, "cannot chown %s: %s", path, strerror(errno));
                return -1;
            }
            size_t used = strlen(all);
            snprintf(all + used, sizeof(all) - used, "%s%s", used ? ":" : "", path);
        }
        setenv(dir_env_names[k], all, 1);
    }
    return 0;
}

static int remove_entry(const char *path, const struct stat *sb, int type, struct FTW *ftw) {
    (void)sb; (void)ftw;
    return type == FTW_DP ? rmdir(path) : unlink(path);
}

void exec_cleanup_runtime_directories(const Unit *unit, int restarting) {
    if (!unit || unit->type != UNIT_SERVICE || !unit->directories[0][0])
        return;
    const char *preserve = unit->runtime_directory_preserve;
    if (strcasecmp(preserve, "yes") == 0 || strcasecmp(preserve, "true") == 0 || strcasecmp(preserve, "1") == 0)
        return;
    if (strcasecmp(preserve, "restart") == 0 && restarting)
        return;

    char base[UNIT_VALUE_LEN];
    if (exec_directory_base(0, base, sizeof(base)) < 0)
        return;
    const char *list = unit->directories[0];
    char name[UNIT_VALUE_LEN];
    while (next_word(&list, name, sizeof(name))) {
        char path[UNIT_VALUE_LEN * 2];
        if (!valid_directory_name(name) || snprintf(path, sizeof(path), "%s/%s", base, name) >= (int)sizeof(path))
            continue;
        nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
    }
}

int apply_unit_exec_context(const Unit *unit, unsigned flags) {
    if (!unit || unit->type != UNIT_SERVICE)
        return 0;

    int privileged = (flags & EXEC_FLAG_PRIVILEGED) != 0;
    Identity id;
    if (resolve_identity(unit, &id) < 0)
        return -1;

    int change_user = !privileged && id.have_uid && id.uid != geteuid();
    int change_group = !privileged && id.have_gid && id.gid != getegid();
    if ((change_user || change_group || (!privileged && id.set_groups && geteuid() != 0 && unit->supplementary_groups[0])) &&
        geteuid() != 0) {
        EXEC_FAIL(unit, "User=/Group= need root (running as uid %u)", (unsigned)geteuid());
        errno = EPERM;
        return -1;
    }

    /* identity variables first, so Environment= and EnvironmentFile= can override them */
    if (!privileged && id.have_uid && id.name[0]) {
        if (!unit_env_defines(unit, "HOME") && id.home[0]) setenv("HOME", id.home, 1);
        if (!unit_env_defines(unit, "USER")) setenv("USER", id.name, 1);
        if (!unit_env_defines(unit, "LOGNAME")) setenv("LOGNAME", id.name, 1);
        if (!unit_env_defines(unit, "SHELL") && id.shell[0]) setenv("SHELL", id.shell, 1);
    }

    if (setup_directories(unit, &id) < 0)
        return -1;

    for (size_t i = 0; i < unit->environment_file.count && i < UNIT_LIST_MAX; i++)
        if (load_environment_file(unit, unit->environment_file.values[i]) < 0)
            return -1;

    if (set_limit(unit, "LimitNOFILE", RLIMIT_NOFILE, unit->limit_nofile) < 0 ||
        set_limit(unit, "LimitCORE", RLIMIT_CORE, unit->limit_core) < 0 ||
        set_limit(unit, "LimitNPROC", RLIMIT_NPROC, unit->limit_nproc) < 0)
        return -1;

    if (unit->nice_value[0]) {
        char *end;
        long v = strtol(unit->nice_value, &end, 10);
        if (*end || end == unit->nice_value || v < -20 || v > 19) {
            EXEC_FAIL(unit, "Nice=%s must be -20..19", unit->nice_value);
            errno = EINVAL;
            return -1;
        }
        if (setpriority(PRIO_PROCESS, 0, (int)v) < 0) {
            EXEC_FAIL(unit, "Nice=%s: %s", unit->nice_value, strerror(errno));
            return -1;
        }
    }
    if (unit->oom_score_adjust[0]) {
        char *end;
        long v = strtol(unit->oom_score_adjust, &end, 10);
        if (*end || end == unit->oom_score_adjust || v < -1000 || v > 1000) {
            EXEC_FAIL(unit, "OOMScoreAdjust=%s must be -1000..1000", unit->oom_score_adjust);
            errno = EINVAL;
            return -1;
        }
        FILE *f = fopen("/proc/self/oom_score_adj", "w");
        int ok = f && fprintf(f, "%ld\n", v) > 0;
        if (f && fclose(f) != 0)
            ok = 0;
        if (!ok) {
            EXEC_FAIL(unit, "OOMScoreAdjust=%s: %s", unit->oom_score_adjust, strerror(errno));
            return -1;
        }
    }
    if (unit->umask_value[0]) {
        mode_t m;
        char *end;
        unsigned long v = strtoul(unit->umask_value, &end, 8);
        if (*end || end == unit->umask_value || v > 0777) {
            EXEC_FAIL(unit, "UMask=%s is not an octal mask", unit->umask_value);
            errno = EINVAL;
            return -1;
        }
        m = (mode_t)v;
        umask(m);
    }

    if (unit->root_directory[0]) {
        if (geteuid() != 0) {
            EXEC_FAIL(unit, "RootDirectory= needs root");
            errno = EPERM;
            return -1;
        }
        if (chroot(unit->root_directory) < 0 || chdir("/") < 0) {
            EXEC_FAIL(unit, "RootDirectory=%s: %s", unit->root_directory, strerror(errno));
            return -1;
        }
    }

    /* sandboxing: namespaces and mounts, the capability bounding set; both need the privileges we still have */
    if (!privileged && (sandbox_apply_namespaces(unit) < 0 || sandbox_apply_privileges(unit) < 0))
        return -1;

    /* drop privileges: groups, then gid, then uid */
    if (change_user || change_group || (!privileged && id.set_groups)) {
        if (!privileged && id.set_groups && setgroups((size_t)id.ngroups, id.groups) < 0 && geteuid() == 0) {
            EXEC_FAIL(unit, "setgroups: %s", strerror(errno));
            return -1;
        }
        if (change_group && setgid(id.gid) < 0) {
            EXEC_FAIL(unit, "setgid(%u): %s", (unsigned)id.gid, strerror(errno));
            return -1;
        }
        if (change_user && setuid(id.uid) < 0) {
            EXEC_FAIL(unit, "setuid(%u): %s", (unsigned)id.uid, strerror(errno));
            return -1;
        }
    }

    if (unit->working_directory[0]) {
        const char *wd = unit->working_directory;
        int optional = 0;
        if (*wd == '-') {
            optional = 1;
            wd++;
        }
        char path[UNIT_VALUE_LEN];
        if (strcmp(wd, "~") == 0) {
            const char *home = id.home[0] ? id.home : getenv("HOME");
            snprintf(path, sizeof(path), "%s", home ? home : "/");
        } else if (expand_specifiers(wd, path, sizeof(path), unit->name) != 0) {
            errno = EINVAL;
            return -1;
        }
        if (chdir(path) < 0 && !(optional && errno == ENOENT)) {
            EXEC_FAIL(unit, "WorkingDirectory=%s: %s", path, strerror(errno));
            return -1;
        }
    } else if (unit->root_directory[0]) {
        /* chroot already moved us to "/" */
    }
    return 0;
}
