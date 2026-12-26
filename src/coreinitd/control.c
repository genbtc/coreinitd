#define _GNU_SOURCE
#include "control.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "exec_hooks.h"
#include "service_manager.h"
#include "job.h"
#include "socket_activation.h"
#include "timerd.h"

#define CONTROL_REQUEST_MAX 2048
#define CONTROL_REPLY_MAX (256 * 1024)
#define CONTROL_TRUNCATED_MARK "\n[output truncated]\n"
#define CONTROL_MAX_CONNECTIONS 8
#define CONTROL_MAX_WORDS 32

extern char **environ;

static const char *const commands[] = {
    "start", "stop", "restart", "reload", "daemon-reload", "status",
    "set-environment", "unset-environment", "show-environment",
    NULL
};

int control_is_command(const char *word) {
    if (!word)
        return 0;
    for (size_t i = 0; commands[i]; i++) {
        if (strcmp(word, commands[i]) == 0)
            return 1;
    }
    return 0;
}

/* ---- socket path ------------------------------------------------------- */

int control_socket_path(const char *override, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return -1;

    const char *env = getenv("COREINITD_SOCKET");
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n;

    if (override && override[0])
        n = snprintf(out, out_len, "%s", override);
    else if (env && env[0])
        n = snprintf(out, out_len, "%s", env);
    else if (xdg && xdg[0])
        n = snprintf(out, out_len, "%s/coreinitd/control.sock", xdg);
    else if (geteuid() == 0)
        n = snprintf(out, out_len, "/run/coreinitd/control.sock");
    else
        n = snprintf(out, out_len, "/tmp/coreinitd-%u/control.sock", (unsigned)geteuid());

    if (n < 0 || (size_t)n >= out_len)
        return -1;

    if ((size_t)n >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "[control] Socket path is too long: %s\n", out);
        return -1;
    }

    return 0;
}

/* Fill sun_path from `path`; -1 if it does not fit (control_socket_path already rejects those). */
static int set_sun_path(struct sockaddr_un *addr, const char *path) {
    size_t len = strlen(path);
    if (len >= sizeof(addr->sun_path))
        return -1;
    memcpy(addr->sun_path, path, len + 1);
    return 0;
}

/* ---- reply helpers ----------------------------------------------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t pos;
    int truncated;
} Reply;

static void say(Reply *r, const char *fmt, ...) {
    if (r->truncated)
        return;

    /* Buffer already exactly full and more output is coming: that is truncation too. */
    if (r->pos >= r->len - 1) {
        r->truncated = 1;
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(r->buf + r->pos, r->len - r->pos, fmt, ap);
    va_end(ap);

    if (n < 0)
        return;

    if ((size_t)n >= r->len - r->pos) {
        r->truncated = 1;
        r->pos = r->len - 1;
        return;
    }
    r->pos += (size_t)n;
}

/*
 * Make a truncated reply say so, instead of silently ending mid-output. The full marker
 * is used when the buffer can hold it; a tiny buffer gets the short form, and one too
 * small even for that is filled with dots. Never writes outside buf[0..len-1].
 */
static void finish_reply(Reply *r) {
    static const char short_mark[] = "[...]";

    if (!r->truncated || !r->buf || r->len == 0)
        return;

    const char *mark = CONTROL_TRUNCATED_MARK;
    size_t mark_len = strlen(mark);

    if (r->len < mark_len + 1) {
        mark = short_mark;
        mark_len = sizeof(short_mark) - 1;
    }

    if (r->len < mark_len + 1) {
        memset(r->buf, '.', r->len - 1);
        r->buf[r->len - 1] = '\0';
        return;
    }

    memcpy(r->buf + (r->len - mark_len - 1), mark, mark_len + 1);
}

/* ---- units ------------------------------------------------------------- */

static Unit *g_units = NULL;
static size_t g_unit_count = 0;

static const char *base_name(const char *name) {
    const char *slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

static int has_unit_suffix(const char *name) {
    return strstr(name, ".service") || strstr(name, ".socket") || strstr(name, ".timer");
}

/* Match by file name or full path; a bare name ("dunst") means "dunst.service". */
static Unit *find_unit(const char *name) {
    for (size_t i = 0; i < g_unit_count; i++) {
        if (g_units[i].name[0] && (strcmp(g_units[i].name, name) == 0 || strcmp(base_name(g_units[i].name), name) == 0))
            return &g_units[i];
    }

    if (!has_unit_suffix(name)) {
        char full[256];
        snprintf(full, sizeof(full), "%s.service", name);
        for (size_t i = 0; i < g_unit_count; i++) {
            if (g_units[i].name[0] && strcmp(base_name(g_units[i].name), full) == 0)
                return &g_units[i];
        }
    }

    /* foo@bar.service: create the instance from the template foo@.service */
    if (strchr(name, '@'))
        return service_manager_instantiate(name);

    return NULL;
}

static const char *type_name(const Unit *u) {
    switch (u->type) {
        case UNIT_SERVICE: return "service";
        case UNIT_SOCKET:  return "socket";
        case UNIT_TIMER:   return "timer";
        case UNIT_TARGET:  return "target";
        default:           return "unknown";
    }
}

/* One-line state for any unit type; *active is set to 1 when the unit is up. */
static void unit_state_text(const Unit *u, char *buf, size_t len, int *active) {
    *active = 0;

    if (u->type == UNIT_SERVICE) {
        service_manager_state_text(u, buf, len, active);
    } else if (u->type == UNIT_SOCKET) {
        if (socket_activation_is_listening(u)) {
            *active = 1;
            const char *addr = socket_activation_first_address(u);
            snprintf(buf, len, "active (listening) on %s", addr ? addr : u->listen_stream);
        } else {
            snprintf(buf, len, "inactive (not listening)");
        }
    } else if (u->type == UNIT_TARGET) {
        *active = u->target_active;
        snprintf(buf, len, u->target_active ? "active" : "inactive (dead)");
    } else if (u->type == UNIT_TIMER) {
        if (timerd_is_active(u)) {
            *active = 1;
            snprintf(buf, len, "active (waiting) for %s", u->timer_unit[0] ? u->timer_unit : "its service");
        } else {
            snprintf(buf, len, "inactive (dead)");
        }
    } else {
        snprintf(buf, len, "unknown");
    }
}

/* ---- commands ---------------------------------------------------------- */

static int cmd_unit_required(Reply *r, const char *verb, int argc) {
    if (argc >= 2)
        return 0;
    say(r, "%s: missing unit name\n", verb);
    return 1;
}

/*
 * Start/stop/restart/reload run as jobs and can take a while (readiness, ExecStop=, timeouts).
 * The reply is therefore deferred: the connection stays open and the client gets its answer when
 * the job finishes. If the job already finished while the request was being handled (or there
 * is no connection, as in unit tests) the reply is produced immediately.
 */
#define CONTROL_STATUS_DEFERRED (-1000)

struct Connection;

typedef struct Deferred {
    struct Connection *conn;     /* NULL: the client went away (or no connection) */
    int in_handler;
    int completed;
    int ok;
    char verb[16];
    Unit *unit;
} Deferred;

static struct Connection *current_conn = NULL;

/* Compose the final text/exit code of a finished job. */
static int deferred_reply(const Deferred *d, Reply *r) {
    char state[160];
    int active = 0;
    const char *name = base_name(d->unit->name);
    unit_state_text(d->unit, state, sizeof(state), &active);

    if (strcmp(d->verb, "reload") == 0) {
        if (d->ok) { say(r, "Reloaded %s\n", name); return 0; }
        say(r, "reload: ExecReload of %s failed (see the daemon log)\n", name);
        return 1;
    }
    if (strcmp(d->verb, "stop") == 0) {
        if (d->ok) { say(r, "Stopped %s: %s\n", name, state); return 0; }
        say(r, "stop: failed to stop %s (see the daemon log)\n", name);
        return 1;
    }
    if (strcmp(d->verb, "restart") == 0) {
        if (d->ok) { say(r, "Restarted %s: %s\n", name, state); return 0; }
        say(r, "restart: failed to restart %s (see the daemon log)\n", name);
        return 1;
    }
    if (d->ok) { say(r, "Started %s: %s\n", name, state); return 0; }
    say(r, "start: failed to start %s: %s (see the daemon log)\n", name, state);
    return 1;
}

static void connection_deferred_done(struct Connection *c, Deferred *d);

static void deferred_finished(Deferred *d, int ok) {
    d->completed = 1;
    d->ok = ok;
    if (d->in_handler)
        return;                       /* the handler will pick the result up */
    if (d->conn)
        connection_deferred_done(d->conn, d);   /* sends the reply; frees d */
    else
        free(d);
}

static void on_job_done(int ok, void *ud) { deferred_finished(ud, ok); }
static void on_reload_done(Unit *unit, int rc, void *ud) { (void)unit; deferred_finished(ud, rc == 0); }

/* After starting an operation: answer now if it finished, otherwise defer the reply. */
static int deferred_settle(Reply *r, Deferred *d) {
    d->in_handler = 0;
    if (d->completed) {
        int code = deferred_reply(d, r);
        free(d);
        return code;
    }
    if (current_conn) {
        return CONTROL_STATUS_DEFERRED;
    }
    /* No connection to answer on (direct calls): let it finish in the background. */
    d->conn = NULL;
    say(r, "%s of %s queued\n", d->verb, base_name(d->unit->name));
    return 0;
}

static Deferred *pending_deferred = NULL;   /* handed from a handler to on_connection_readable */

static Deferred *deferred_new(const char *verb, Unit *u) {
    Deferred *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->in_handler = 1;
    snprintf(d->verb, sizeof(d->verb), "%s", verb);
    d->unit = u;
    return d;
}

/* Sockets and timers need no job: opening or closing the listeners / the timer is immediate. */
static int cmd_start_stop_activator(Reply *r, const char *verb, Unit *u) {
    int is_socket = u->type == UNIT_SOCKET;
    int is_start = strcmp(verb, "start") == 0, is_stop = strcmp(verb, "stop") == 0;
    char state[200];
    int active = 0;

    if (!is_stop && u->refuse_manual_start) {
        say(r, "%s: %s refuses manual start (RefuseManualStart=yes)\n", verb, base_name(u->name));
        return 1;
    }
    if (!is_start && u->refuse_manual_stop) {
        say(r, "%s: %s refuses manual stop (RefuseManualStop=yes)\n", verb, base_name(u->name));
        return 1;
    }

    unit_state_text(u, state, sizeof(state), &active);
    if (!is_start) {
        if (active) {
            if (is_socket) socket_activation_stop_unit(u); else timerd_stop_unit(u);
        } else if (is_stop) {
            say(r, "%s is not running\n", base_name(u->name));
            return 0;
        }
    }
    if (!is_stop) {
        unit_state_text(u, state, sizeof(state), &active);
        if (active) {
            say(r, "%s is already running: %s\n", base_name(u->name), state);
            return 0;
        }
        if (is_socket) socket_activation_start_unit(u); else timerd_start_unit(u);
    }
    unit_state_text(u, state, sizeof(state), &active);
    if (is_stop ? active : !active) {
        say(r, "%s: failed to %s %s: %s (see the daemon log)\n", verb, verb, base_name(u->name), state);
        return 1;
    }
    say(r, "%s %s: %s\n", is_stop ? "Stopped" : (strcmp(verb, "restart") == 0 ? "Restarted" : "Started"),
        base_name(u->name), state);
    return 0;
}

static int cmd_start_stop_restart(Reply *r, const char *verb, const char *name) {
    Unit *u = find_unit(name);
    if (!u) {
        say(r, "%s: unit %s not found\n", verb, name);
        return CONTROL_STATUS_NO_SUCH_UNIT;
    }

    if (u->type == UNIT_SOCKET || u->type == UNIT_TIMER)
        return cmd_start_stop_activator(r, verb, u);
    if (u->type != UNIT_SERVICE && u->type != UNIT_TARGET) {
        say(r, "%s: %s is a %s unit and cannot be started or stopped\n", verb, base_name(u->name), type_name(u));
        return 1;
    }

    int is_start = strcmp(verb, "start") == 0, is_stop = strcmp(verb, "stop") == 0;
    if ((!is_stop && u->refuse_manual_start) || (!is_start && u->refuse_manual_stop)) {
        say(r, "%s: %s refuses manual %s (%s=yes)\n", verb, base_name(u->name),
            (!is_stop && u->refuse_manual_start) ? "start" : "stop",
            (!is_stop && u->refuse_manual_start) ? "RefuseManualStart" : "RefuseManualStop");
        return 1;
    }

    char state[160];
    int active = 0;

    if (strcmp(verb, "start") == 0) {
        unit_state_text(u, state, sizeof(state), &active);
        if (active) {
            say(r, "%s is already running: %s\n", base_name(u->name), state);
            return 0;
        }
    } else if (strcmp(verb, "stop") == 0) {
        unit_state_text(u, state, sizeof(state), &active);
        if (!active && !(u->type == UNIT_SERVICE && service_manager_is_busy(u))) {
            say(r, "%s is not running\n", base_name(u->name));
            return 0;
        }
    }

    Deferred *d = deferred_new(verb, u);
    if (!d) {
        say(r, "%s: out of memory\n", verb);
        return 1;
    }

    int rc;
    if (strcmp(verb, "start") == 0)
        rc = job_start(&u, 1, on_job_done, d);
    else if (strcmp(verb, "stop") == 0)
        rc = job_stop(u, on_job_done, d);
    else
        rc = job_restart(u, on_job_done, d);

    if (rc < 0) {
        free(d);
        say(r, "%s: failed to %s %s (see the daemon log)\n", verb, verb, base_name(u->name));
        return 1;
    }

    int code = deferred_settle(r, d);
    if (code == CONTROL_STATUS_DEFERRED)
        pending_deferred = d;
    return code;
}

static int cmd_reload(Reply *r, const char *name) {
    Unit *u = find_unit(name);
    if (!u) {
        say(r, "reload: unit %s not found\n", name);
        return CONTROL_STATUS_NO_SUCH_UNIT;
    }
    if (u->type != UNIT_SERVICE) {
        say(r, "reload: %s is not a service\n", base_name(u->name));
        return 1;
    }

    Deferred *d = deferred_new("reload", u);
    if (!d) {
        say(r, "reload: out of memory\n");
        return 1;
    }

    switch (service_manager_reload(u, on_reload_done, d)) {
    case 0: {
        int code = deferred_settle(r, d);
        if (code == CONTROL_STATUS_DEFERRED)
            pending_deferred = d;
        return code;
    }
    case 1:
        free(d);
        say(r, "reload: %s is not running\n", base_name(u->name));
        return CONTROL_STATUS_NOT_ACTIVE;
    case 2:
        free(d);
        say(r, "reload: %s has no ExecReload= and does not support reload\n", base_name(u->name));
        return 1;
    default:
        free(d);
        say(r, "reload: ExecReload of %s failed (see the daemon log)\n", base_name(u->name));
        return 1;
    }
}

static int cmd_status(Reply *r, int argc, char **argv) {
    char state[200];
    int active = 0;

    if (argc < 2) {
        say(r, "TYPE\tNAME\tSTATE\n");
        for (size_t i = 0; i < g_unit_count; i++) {
            if (!g_units[i].name[0])
                continue;
            unit_state_text(&g_units[i], state, sizeof(state), &active);
            say(r, "%s\t%s\t%s\n", type_name(&g_units[i]), base_name(g_units[i].name), state);
        }
        return 0;
    }

    Unit *u = find_unit(argv[1]);
    if (!u) {
        say(r, "status: unit %s not found\n", argv[1]);
        return CONTROL_STATUS_NO_SUCH_UNIT;
    }

    unit_state_text(u, state, sizeof(state), &active);
    say(r, "%s (%s)%s%s\n", base_name(u->name), type_name(u),
        u->description[0] ? " - " : "", u->description);
    say(r, "   Loaded: %s\n", u->name);
    say(r, "   Active: %s\n", state);
    if (u->type == UNIT_SERVICE && u->exec_start[0])
        say(r, "  ExecStart: %s\n", u->exec_start);
    return active ? 0 : CONTROL_STATUS_NOT_ACTIVE;
}

static int cmd_set_environment(Reply *r, int argc, char **argv) {
    if (argc < 2) {
        say(r, "set-environment: expected VAR=VALUE...\n");
        return 1;
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (manager_env_set(argv[i]) != 0) {
            say(r, "set-environment: invalid assignment '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int cmd_unset_environment(Reply *r, int argc, char **argv) {
    if (argc < 2) {
        say(r, "unset-environment: expected a variable name\n");
        return 1;
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (manager_env_unset(argv[i]) != 0) {
            say(r, "unset-environment: invalid name '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int cmd_show_environment(Reply *r) {
    for (char **e = environ; e && *e; e++)
        say(r, "%s\n", *e);
    return 0;
}

static int (*reload_handler)(char *msg, size_t len) = NULL;

void control_set_reload_handler(int (*fn)(char *msg, size_t len)) {
    reload_handler = fn;
}

static int handle_request(const char *line, Reply *r_out);

int control_handle_request(const char *line, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return 1;
    out[0] = '\0';

    Reply r = { out, out_len, 0, 0 };
    int code = handle_request(line, &r);
    finish_reply(&r);
    return code;
}

static int handle_request(const char *line, Reply *r_out) {
    Reply *r = r_out;

    char storage[CONTROL_REQUEST_MAX + 1];
    char *argv[CONTROL_MAX_WORDS];
    int argc = line ? exec_split_words(line, storage, sizeof(storage), argv, CONTROL_MAX_WORDS) : -1;

    if (argc < 0) {
        say(r, "malformed request (unterminated quote or too many words)\n");
        return 1;
    }
    if (argc == 0) {
        say(r, "empty request\n");
        return 1;
    }

    const char *verb = argv[0];

    if (strcmp(verb, "start") == 0 || strcmp(verb, "stop") == 0 || strcmp(verb, "restart") == 0) {
        if (cmd_unit_required(r, verb, argc))
            return 1;
        return cmd_start_stop_restart(r, verb, argv[1]);
    }
    if (strcmp(verb, "reload") == 0) {
        if (cmd_unit_required(r, verb, argc))
            return 1;
        return cmd_reload(r, argv[1]);
    }
    if (strcmp(verb, "daemon-reload") == 0 || strcmp(verb, "reload-units") == 0) {
        if (!reload_handler) {
            say(r, "daemon-reload: not supported by this daemon\n");
            return 1;
        }
        char msg[1024] = "";
        int code = reload_handler(msg, sizeof(msg));
        say(r, "%s", msg);
        return code;
    }
    if (strcmp(verb, "status") == 0)
        return cmd_status(r, argc, argv);
    if (strcmp(verb, "set-environment") == 0)
        return cmd_set_environment(r, argc, argv);
    if (strcmp(verb, "unset-environment") == 0)
        return cmd_unset_environment(r, argc, argv);
    if (strcmp(verb, "show-environment") == 0)
        return cmd_show_environment(r);

    say(r, "unknown command: %s\n", verb);
    return 1;
}

/* ---- server ------------------------------------------------------------ */

typedef struct Connection {
    int fd;
    char buf[CONTROL_REQUEST_MAX];
    size_t len;
    sd_event_source *source;
    Deferred *deferred;          /* request whose reply is still pending */
} Connection;

static int listen_fd = -1;
static sd_event_source *listen_source = NULL;
static char socket_path[256];
static int owns_socket = 0;
static int connection_count = 0;

static void close_connection(Connection *c) {
    if (c->deferred)
        c->deferred->conn = NULL;    /* the job callback frees it when it finishes */
    if (c->source)
        sd_event_source_unref(c->source);
    if (c->fd >= 0)
        close(c->fd);
    free(c);
    connection_count--;
}

/* Write all of `data` to a non-blocking socket; give a stalled client at most ~2s. */
static void send_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    int stalls = 0;

    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            stalls = 0;
            continue;
        }

        if (n < 0 && errno == EINTR)
            continue;

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && stalls++ < 20) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            poll(&pfd, 1, 100);
            continue;
        }

        return;   /* client went away or is not reading */
    }
}

static void send_reply(int fd, int code, const char *text) {
    char head[32];
    int n = snprintf(head, sizeof(head), "%d\n", code);
    send_all(fd, head, (size_t)n);
    if (text && text[0])
        send_all(fd, text, strlen(text));
}

static void connection_deferred_done(struct Connection *conn, Deferred *d) {
    Connection *c = conn;
    char *reply = malloc(CONTROL_REPLY_MAX);
    c->deferred = NULL;
    if (reply) {
        Reply r = { reply, CONTROL_REPLY_MAX, 0, 0 };
        reply[0] = '\0';
        int code = deferred_reply(d, &r);
        finish_reply(&r);
        send_reply(c->fd, code, reply);
        free(reply);
    } else {
        send_reply(c->fd, 1, "out of memory\n");
    }
    free(d);
    close_connection(c);
}

static int on_connection_readable(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)s;
    (void)revents;
    Connection *c = userdata;

    if (c->deferred) {                     /* waiting for a job: only watch for the client leaving */
        char scratch[64];
        ssize_t k = recv(fd, scratch, sizeof(scratch), 0);
        if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR))
            close_connection(c);
        return 0;
    }

    ssize_t n = recv(fd, c->buf + c->len, sizeof(c->buf) - c->len - 1, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EINTR)
            return 0;
        close_connection(c);
        return 0;
    }
    if (n == 0) {   /* client went away before sending a full line */
        close_connection(c);
        return 0;
    }

    c->len += (size_t)n;
    c->buf[c->len] = '\0';

    char *nl = memchr(c->buf, '\n', c->len);
    if (!nl) {
        if (c->len >= sizeof(c->buf) - 1) {
            send_reply(fd, 1, "request too long\n");
            close_connection(c);
        }
        return 0;
    }

    *nl = '\0';

    char *reply = malloc(CONTROL_REPLY_MAX);
    if (!reply) {
        send_reply(fd, 1, "out of memory\n");
        close_connection(c);
        return 0;
    }

    fprintf(stderr, "[control] Request: %s\n", c->buf);
    current_conn = c;
    pending_deferred = NULL;
    int code = control_handle_request(c->buf, reply, CONTROL_REPLY_MAX);
    current_conn = NULL;

    if (code == CONTROL_STATUS_DEFERRED && pending_deferred) {
        free(reply);
        c->deferred = pending_deferred;
        pending_deferred->conn = c;
        pending_deferred = NULL;
        return 0;                          /* the reply is sent when the job finishes */
    }

    send_reply(fd, code, reply);
    free(reply);
    close_connection(c);
    return 0;
}

static int on_listen_readable(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)revents;
    (void)userdata;

    int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (cfd < 0)
        return 0;

    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) < 0 ||
        (cred.uid != geteuid() && cred.uid != 0)) {
        fprintf(stderr, "[control] Rejected connection from another user\n");
        close(cfd);
        return 0;
    }

    if (connection_count >= CONTROL_MAX_CONNECTIONS) {
        send_reply(cfd, 1, "too many control connections\n");
        close(cfd);
        return 0;
    }

    Connection *c = calloc(1, sizeof(*c));
    if (!c) {
        close(cfd);
        return 0;
    }
    c->fd = cfd;
    connection_count++;

    if (sd_event_add_io(sd_event_source_get_event(s), &c->source, cfd, EPOLLIN,
                        on_connection_readable, c) < 0) {
        close_connection(c);
    }
    return 0;
}

/* 1 = a live daemon answers on `path`, 0 = nothing there / stale, -1 = not a socket. */
static int socket_in_use(const char *path) {
    struct stat st;
    if (stat(path, &st) < 0)
        return 0;
    if (!S_ISSOCK(st.st_mode))
        return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (set_sun_path(&addr, path) < 0) { close(fd); return 0; }

    int alive = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return alive;
}

static int ensure_parent_dir(const char *path) {
    char dir[sizeof(socket_path)];
    snprintf(dir, sizeof(dir), "%s", path);

    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir)
        return 0;
    *slash = '\0';

    if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
        fprintf(stderr, "[control] mkdir(%s) failed: %s\n", dir, strerror(errno));
        return -1;
    }
    return 0;
}

int control_start(sd_event *ev, Unit *units, size_t unit_count, const char *override) {
    g_units = units;
    g_unit_count = unit_count;
    size_t registry_count = 0;
    Unit *registry = service_manager_units(&registry_count);
    if (registry == units && registry_count > unit_count)       /* include template instances */
        g_unit_count = registry_count;

    if (!ev || control_socket_path(override, socket_path, sizeof(socket_path)) < 0)
        return -1;

    if (ensure_parent_dir(socket_path) < 0)
        return -1;

    int in_use = socket_in_use(socket_path);
    if (in_use == 1) {
        fprintf(stderr, "[control] %s is already served by another coreinitd; control commands disabled "
                        "for this instance (use --control-socket PATH for a separate one)\n", socket_path);
        return -1;
    }
    if (in_use < 0) {
        fprintf(stderr, "[control] %s exists and is not a socket; control commands disabled\n", socket_path);
        return -1;
    }
    unlink(socket_path);   /* stale socket from a previous run */

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        fprintf(stderr, "[control] socket() failed: %s\n", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (set_sun_path(&addr, socket_path) < 0) { close(fd); return -1; }

    mode_t old_umask = umask(0177);   /* socket file ends up 0600 */
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    int bind_errno = errno;
    umask(old_umask);

    if (rc < 0) {
        fprintf(stderr, "[control] bind(%s) failed: %s\n", socket_path, strerror(bind_errno));
        close(fd);
        return -1;
    }

    if (listen(fd, 8) < 0 ||
        sd_event_add_io(ev, &listen_source, fd, EPOLLIN, on_listen_readable, NULL) < 0) {
        fprintf(stderr, "[control] Could not start listening on %s\n", socket_path);
        close(fd);
        unlink(socket_path);
        return -1;
    }

    listen_fd = fd;
    owns_socket = 1;
    fprintf(stderr, "[control] Listening on %s\n", socket_path);
    return 0;
}

void control_stop(void) {
    if (listen_source) {
        sd_event_source_unref(listen_source);
        listen_source = NULL;
    }
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
    if (owns_socket) {
        unlink(socket_path);
        owns_socket = 0;
    }
}

/* ---- client ------------------------------------------------------------ */

/* Append `arg` to `line`, quoting it when it contains spaces or quotes. */
static int append_arg(char *line, size_t len, size_t *pos, const char *arg) {
    int needs_quote = arg[0] == '\0' || strpbrk(arg, " \t\"'\\") != NULL;
    size_t p = *pos;

    if (p + 1 >= len)
        return -1;
    if (p > 0)
        line[p++] = ' ';

    if (needs_quote && p + 1 < len)
        line[p++] = '"';

    for (const char *a = arg; *a; a++) {
        if (needs_quote && (*a == '"' || *a == '\\')) {
            if (p + 2 >= len)
                return -1;
            line[p++] = '\\';
        }
        if (p + 1 >= len)
            return -1;
        line[p++] = *a;
    }

    if (needs_quote) {
        if (p + 1 >= len)
            return -1;
        line[p++] = '"';
    }

    line[p] = '\0';
    *pos = p;
    return 0;
}

int control_client(const char *override, int argc, char **argv) {
    char path[256];
    if (control_socket_path(override, path, sizeof(path)) < 0)
        return 1;

    char line[CONTROL_REQUEST_MAX];
    size_t pos = 0;
    line[0] = '\0';
    for (int i = 0; i < argc; i++) {
        if (append_arg(line, sizeof(line) - 2, &pos, argv[i]) < 0) {
            fprintf(stderr, "coreinitd: command line is too long\n");
            return 1;
        }
    }
    line[pos++] = '\n';
    line[pos] = '\0';

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("coreinitd: socket");
        return 1;
    }

    /* start/stop/restart/reload are answered when the job finishes: wait as long as it takes. */
    int long_verb = argc > 0 && (strcmp(argv[0], "start") == 0 || strcmp(argv[0], "stop") == 0 ||
                                 strcmp(argv[0], "restart") == 0 || strcmp(argv[0], "reload") == 0);
    struct timeval tv = { long_verb ? 0 : 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (set_sun_path(&addr, path) < 0) {
        fprintf(stderr, "coreinitd: socket path is too long: %s\n", path);
        close(fd);
        return 1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "coreinitd: cannot reach the daemon at %s: %s\n"
                        "Is coreinitd running? (set --control-socket PATH or COREINITD_SOCKET if it uses another socket)\n",
                path, strerror(errno));
        close(fd);
        return CONTROL_EXIT_NO_DAEMON;
    }

    if (send(fd, line, pos, MSG_NOSIGNAL) < 0) {
        perror("coreinitd: send");
        close(fd);
        return 1;
    }

    char *reply = malloc(CONTROL_REPLY_MAX + 1);
    if (!reply) {
        close(fd);
        return 1;
    }

    size_t got = 0;
    for (;;) {
        ssize_t n = recv(fd, reply + got, CONTROL_REPLY_MAX - got, 0);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (got >= CONTROL_REPLY_MAX)
            break;
    }
    close(fd);
    reply[got] = '\0';

    if (got == 0) {
        fprintf(stderr, "coreinitd: no reply from the daemon\n");
        free(reply);
        return 1;
    }

    char *end = NULL;
    long code = strtol(reply, &end, 10);
    if (end == reply) {
        fprintf(stderr, "coreinitd: malformed reply from the daemon\n");
        free(reply);
        return 1;
    }

    const char *body = (*end == '\n') ? end + 1 : end;
    /* `status` text is normal output even when it exits 3 (inactive); only errors go to stderr. */
    int is_status = argc > 0 && strcmp(argv[0], "status") == 0;
    fputs(body, (code == 0 || (is_status && code != CONTROL_STATUS_NO_SUCH_UNIT)) ? stdout : stderr);

    free(reply);
    return (int)code;
}
