#define _GNU_SOURCE
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stddef.h>
#include <sys/stat.h>
#include <systemd/sd-event.h>
#include "unit_loader.h"
#include "service_manager.h"
#include "job.h"
#include "socket_activation.h"
#include "config.h"
#include "spawn_env.h"
#include "exec_hooks.h"

static SocketActivation sockets[COREINITD_MAX_SOCKETS_CAPACITY];
static size_t socket_count = 0;
static Unit *all_units = NULL;
static sd_event *event_for_timers = NULL;
static size_t unit_total = 0;

static const char *unit_basename(const char *name) {
    const char *slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

static Unit *find_matching_service(const Unit *socket_unit, Unit *units, size_t count) {
    char expected[128];
    const char *socket_name = unit_basename(socket_unit->name);

    if (socket_unit->service[0])
        snprintf(expected, sizeof(expected), "%s", socket_unit->service);
    else if (socket_unit->accept) {                 /* Accept=yes: foo.socket -> template foo@.service */
        snprintf(expected, sizeof(expected), "%s", socket_name);
        char *ext = strstr(expected, ".socket");
        if (ext) *ext = '\0';
        strncat(expected, "@.service", sizeof(expected) - strlen(expected) - 1);
    } else {
        snprintf(expected, sizeof(expected), "%s", socket_name);
        char *ext = strstr(expected, ".socket");
        if (ext) *ext = '\0';
        strncat(expected, ".service", sizeof(expected) - strlen(expected) - 1);
    }

    fprintf(stderr, "[socket_activation] Looking for service %s for socket %s\n",
            expected, socket_name);

    for (size_t i = 0; i < count; i++) {
        if (units[i].type != UNIT_SERVICE)
            continue;

        const char *service_name = unit_basename(units[i].name);
        if (strcmp(service_name, expected) == 0) {
            fprintf(stderr, "[socket_activation] Matched socket %s to service %s\n",
                    socket_name, service_name);
            return &units[i];
        }
    }
    return NULL;
}

static int make_socket_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int is_unix_path(const char *listen_stream) {
    return listen_stream && listen_stream[0] == '/';
}

/* Expand %t, %h, ... in ListenStream= before it is used as a path or address. */
static int expand_listen_stream(Unit *u) {
    if (!strchr(u->listen_stream, '%'))
        return 0;

    char expanded[sizeof(u->listen_stream)];
    if (expand_specifiers(u->listen_stream, expanded, sizeof(expanded), u->name) != 0) {
        fprintf(stderr, "[socket_activation] Cannot expand specifiers in ListenStream of %s\n", u->name);
        return -1;
    }

    snprintf(u->listen_stream, sizeof(u->listen_stream), "%s", expanded);
    return 0;
}

/* Create missing parent directories of a UNIX socket path; the last one gets DirectoryMode=. */
static int ensure_parent_dir(const Unit *u) {
    char dir[sizeof(u->listen_stream)];
    snprintf(dir, sizeof(dir), "%s", u->listen_stream);

    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir)
        return 0;
    *slash = '\0';

    mode_t mode = 0755;
    if (u->directory_mode[0]) {
        char *end = NULL;
        long parsed = strtol(u->directory_mode, &end, 8);
        if (end && *end == '\0' && parsed >= 0 && parsed <= 0777)
            mode = (mode_t)parsed;
    }

    for (char *p = dir + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
            fprintf(stderr, "[socket_activation] mkdir(%s) failed for %s: %s\n",
                    dir, u->name, strerror(errno));
            return -1;
        }
        *p = '/';
    }

    if (mkdir(dir, mode) < 0 && errno != EEXIST) {
        fprintf(stderr, "[socket_activation] mkdir(%s) failed for %s: %s\n",
                dir, u->name, strerror(errno));
        return -1;
    }

    return 0;
}

static int validate_unix_socket_path(Unit *u) {
    size_t len = strlen(u->listen_stream);

    if (!is_unix_path(u->listen_stream))
        return -1;

    if (len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr,
                "[socket_activation] %s ListenStream path is too long (%zu >= %zu): %s\n",
                u->name, len, sizeof(((struct sockaddr_un *)0)->sun_path), u->listen_stream);
        return -1;
    }

    return 0;
}

static int parse_listen_stream_inet(const char *listen_stream, struct sockaddr_in *addr) {
    char endpoint[256];
    char ip[64] = "0.0.0.0";
    char *host;
    char *port_str;
    char *end = NULL;
    unsigned long port;

    snprintf(endpoint, sizeof(endpoint), "%s", listen_stream);
    port_str = strrchr(endpoint, ':');
    if (!port_str) {
        fprintf(stderr, "[socket_activation] ListenStream '%s' is neither UNIX path nor host:port\n",
                listen_stream);
        return -1;
    }

    *port_str++ = '\0';
    host = endpoint;
    if (host[0]) {
        if (strlen(host) >= sizeof(ip)) {
            fprintf(stderr, "[socket_activation] IPv4 address too long in ListenStream '%s'\n", listen_stream);
            return -1;
        }
        memcpy(ip, host, strlen(host) + 1);
    }

    port = strtoul(port_str, &end, 10);
    if (!port_str[0] || (end && *end) || port == 0 || port > 65535) {
        fprintf(stderr, "[socket_activation] Invalid TCP port in ListenStream '%s'\n", listen_stream);
        return -1;
    }

    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    if (strcmp(ip, "0.0.0.0") == 0 || strcmp(ip, "*") == 0)
        addr->sin_addr.s_addr = INADDR_ANY;
    else if (inet_pton(AF_INET, ip, &addr->sin_addr) != 1) {
        fprintf(stderr, "[socket_activation] Invalid IPv4 address in ListenStream '%s'\n", listen_stream);
        return -1;
    }

    return 0;
}

/* ---- Accept=yes: one service instance per connection ------------------------------- */

typedef struct AcceptInstance {
    struct AcceptInstance *next;
    unsigned long id;
    Unit *unit;                 /* registry slot of name@id.service (see service_manager_instantiate) */
    int fd;                     /* the client connection until the service has inherited it */
    const SocketActivation *sa;
    int dead;                   /* stopped or failed: waiting for the sweep to free it */
} AcceptInstance;

static AcceptInstance *instances = NULL;
static unsigned long instance_counter = 0;
static sd_event_source *sweep_source = NULL;

static AcceptInstance *find_instance(const Unit *unit) {
    for (AcceptInstance *i = instances; i; i = i->next)
        if (i->unit == unit)
            return i;
    return NULL;
}

static AcceptInstance *find_instance_by_id(unsigned long id) {
    for (AcceptInstance *i = instances; i; i = i->next)
        if (i->id == id)
            return i;
    return NULL;
}

static void close_instance_fd(AcceptInstance *inst) {
    if (inst->fd >= 0) {
        close(inst->fd);
        inst->fd = -1;
    }
}

static void free_instance(AcceptInstance *inst) {
    for (AcceptInstance **p = &instances; *p; p = &(*p)->next)
        if (*p == inst) {
            *p = inst->next;
            break;
        }
    close_instance_fd(inst);
    free(inst);
}

/* Instances are freed outside the service manager's callbacks (it still uses the entry afterwards). */
static int on_sweep(sd_event_source *s, void *userdata) {
    (void)userdata;
    sd_event_source_unref(s);
    sweep_source = NULL;

    AcceptInstance *next;
    for (AcceptInstance *inst = instances; inst; inst = next) {
        next = inst->next;
        if (!inst->dead)
            continue;
        inst->unit->instance = 1;                  /* no longer pinned: the registry may reclaim it */
        if (service_manager_free_instance(inst->unit) == 0) {
            free_instance(inst);
        } else if (service_manager_is_busy(inst->unit)) {
            inst->unit->instance = 2;
            inst->dead = 0;                        /* restarting or still running: wait for the next event */
        } else {
            free_instance(inst);                   /* the registry slot is reclaimed by its own GC */
        }
    }
    return 0;
}

static void schedule_sweep(void) {
    if (!sweep_source && event_for_timers)
        sd_event_add_defer(event_for_timers, &sweep_source, on_sweep, NULL);
}

static int instance_count_for(const SocketActivation *sa) {
    int n = 0;
    for (AcceptInstance *i = instances; i; i = i->next)
        if (i->sa == sa)
            n++;
    return n;
}

static void instance_mark_dead(AcceptInstance *inst) {
    close_instance_fd(inst);
    inst->dead = 1;
    schedule_sweep();
}

/* The job for an instance finished; if it failed before the service ever started (a Requires=
 * dependency failed, say) no service event will follow. */
static void on_instance_job_done(int ok, void *userdata) {
    AcceptInstance *inst = find_instance_by_id((unsigned long)(uintptr_t)userdata);
    if (!inst || ok || inst->dead)
        return;
    if (!service_manager_is_busy(inst->unit))
        instance_mark_dead(inst);
}

/* REMOTE_ADDR= / REMOTE_PORT= for TCP peers, as systemd does for Accept=yes services. */
static void add_peer_environment(Unit *u, int client) {
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    char host[INET6_ADDRSTRLEN] = "";
    unsigned port = 0;

    if (getpeername(client, (struct sockaddr *)&ss, &len) < 0)
        return;
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)&ss;
        inet_ntop(AF_INET, &in->sin_addr, host, sizeof(host));
        port = ntohs(in->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&ss;
        inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof(host));
        port = ntohs(in6->sin6_port);
    } else {
        return;
    }
    if (u->environment.count + 2 > UNIT_LIST_MAX)
        return;
    snprintf(u->environment.values[u->environment.count++], UNIT_VALUE_LEN, "REMOTE_ADDR=%s", host);
    snprintf(u->environment.values[u->environment.count++], UNIT_VALUE_LEN, "REMOTE_PORT=%u", port);
}

static void accept_connections(SocketActivation *sa, int fd) {
    int limit = sa->unit->max_connections > 0 ? sa->unit->max_connections : 64;

    for (;;) {
        /* the client socket stays blocking: inetd-style services read it directly */
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                fprintf(stderr, "[socket_activation] accept4 failed for %s: %s\n", sa->unit->name, strerror(errno));
            if (errno == EINTR)
                continue;
            return;
        }

        if (!sa->service) {
            fprintf(stderr, "[socket_activation] No template service for %s; closing the connection\n", sa->unit->name);
            close(client);
            continue;
        }
        if (instance_count_for(sa) >= limit) {
            fprintf(stderr, "[socket_activation] %s: MaxConnections=%d reached; closing the connection\n",
                    sa->unit->name, limit);
            close(client);
            continue;
        }

        /* name@N.service, from the template name@.service */
        const char *tb = unit_basename(sa->service->name);
        const char *at = strstr(tb, "@.");
        char iname[128];
        int w = at ? snprintf(iname, sizeof(iname), "%.*s%lu%s", (int)(at - tb) + 1, tb, instance_counter, at + 1) : -1;
        AcceptInstance *inst = calloc(1, sizeof(*inst));
        Unit *u = (inst && w > 0 && (size_t)w < sizeof(iname)) ? service_manager_instantiate(iname) : NULL;
        if (!inst || !u) {
            fprintf(stderr, "[socket_activation] Cannot create an instance of %s; closing the connection\n",
                    sa->service->name);
            free(inst);
            close(client);
            continue;
        }
        inst->id = instance_counter++;
        u->instance = 2;
        if (u->restart[0] && strcasecmp(u->restart, "no") != 0) {
            fprintf(stderr, "[socket_activation] %s: Restart=%s is ignored for Accept=yes instances\n",
                    unit_basename(u->name), u->restart);
            snprintf(u->restart, sizeof(u->restart), "no");
        }
        add_peer_environment(u, client);
        inst->unit = u;
        inst->fd = client;
        inst->sa = sa;
        inst->next = instances;
        instances = inst;

        fprintf(stderr, "[socket_activation] Accepted connection on %s; starting %s\n", sa->unit->name,
                unit_basename(u->name));
        /* Through the job engine: the template's Requires=/Wants= are pulled in and After=/Before= honoured. */
        if (job_start(&u, 1, on_instance_job_done, (void *)(uintptr_t)inst->id) < 0)
            instance_mark_dead(inst);
    }
}

static void activate_matching_service(SocketActivation *sa) {
    Unit *service = find_matching_service(sa->unit, all_units, unit_total);
    if (service) {
        fprintf(stderr, "[socket_activation] Activating service %s for socket %s\n",
                service->name, sa->unit->name);
        job_start(&service, 1, NULL, NULL);
    } else {
        fprintf(stderr, "[socket_activation] No matching service for socket %s\n", sa->unit->name);
    }
}

/* Watch (or stop watching) every socket that activates `service`. While the service runs it
 * owns the listening sockets; watching them would spin on a readable socket nobody accepts. */
static void set_service_sockets_enabled(const Unit *service, int enabled) {
    for (size_t i = 0; i < socket_count; i++) {
        SocketActivation *sa = &sockets[i];
        if (sa->service != service || !sa->event_source)
            continue;
        if (!enabled && sa->rearm_timer)
            sa->rearm_timer = sd_event_source_unref(sa->rearm_timer);
        sd_event_source_set_enabled(sa->event_source, enabled ? SD_EVENT_ON : SD_EVENT_OFF);
    }
}

static int on_rearm_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    SocketActivation *sa = userdata;
    sd_event_source_unref(s);
    sa->rearm_timer = NULL;
    if (sa->service && !service_manager_is_busy(sa->service))
        set_service_sockets_enabled(sa->service, 1);
    return 0;
}

static void on_service_event(Unit *unit, ServiceEvent ev, void *userdata) {
    (void)userdata;

    AcceptInstance *inst = find_instance(unit);
    if (inst) {
        close_instance_fd(inst);                   /* the service has its own copy by now */
        if (ev != SERVICE_EVENT_STARTED)
            instance_mark_dead(inst);
        return;
    }
    for (size_t i = 0; i < socket_count; i++) {
        SocketActivation *sa = &sockets[i];
        if (sa->service != unit)
            continue;

        if (ev == SERVICE_EVENT_STARTED) {
            set_service_sockets_enabled(unit, 0);
        } else if (ev == SERVICE_EVENT_STOPPED) {
            if (!service_manager_is_busy(unit)) {     /* not about to restart by itself */
                fprintf(stderr, "[socket_activation] %s stopped; listening on %s again\n",
                        unit->name, sa->unit->name);
                if (sa->event_source)
                    sd_event_source_set_enabled(sa->event_source, SD_EVENT_ON);
            }
        } else if (ev == SERVICE_EVENT_START_FAILED && sa->event_source && !sa->rearm_timer && event_for_timers) {
            /* A failing service must not be restarted in a tight loop by a waiting client. */
            uint64_t now;
            if (sd_event_now(event_for_timers, CLOCK_MONOTONIC, &now) >= 0 &&
                sd_event_add_time(event_for_timers, &sa->rearm_timer, CLOCK_MONOTONIC, now + 1000000, 0,
                                  on_rearm_timer, sa) < 0)
                sa->rearm_timer = NULL;
        }
    }
}

/* The client connection of an Accept=yes instance, for StandardInput=socket (see spawn_env.c). */
static int connection_fd_for(const Unit *unit) {
    AcceptInstance *inst = find_instance(unit);
    return inst ? inst->fd : -1;
}

/* Listening sockets of `service`, for the LISTEN_FDS protocol (see service_manager.h). */
static int provide_fds(const Unit *service, int *fds, const char **names, int max) {
    for (AcceptInstance *i = instances; i; i = i->next)
        if (i->unit == service && i->fd >= 0 && max > 0) {
            fds[0] = i->fd;
            names[0] = "connection";
            return 1;
        }

    const SocketActivation *picked[64];
    int n = 0;
    for (size_t i = 0; i < socket_count && n < max && n < 64; i++)
        if (sockets[i].service == service && sockets[i].fd >= 0 && !sockets[i].unit->accept)
            picked[n++] = &sockets[i];

    /* Directory order is arbitrary: order by unit name so fds 3.. are stable across runs. */
    for (int i = 1; i < n; i++) {
        const SocketActivation *key = picked[i];
        int j = i - 1;
        while (j >= 0 && strcmp(unit_basename(picked[j]->unit->name), unit_basename(key->unit->name)) > 0) {
            picked[j + 1] = picked[j];
            j--;
        }
        picked[j + 1] = key;
    }
    for (int i = 0; i < n; i++) {
        fds[i] = picked[i]->fd;
        names[i] = picked[i]->fd_name;
    }
    return n;
}

static int on_socket_event(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)s;
    SocketActivation *sa = userdata;

    if (!sa || !sa->unit)
        return 0;

    if (revents & (EPOLLERR | EPOLLHUP)) {
        fprintf(stderr, "[socket_activation] Error/hangup event on %s (revents=0x%x)\n",
                sa->unit->name, revents);
    }

    if (!(revents & (EPOLLIN | EPOLLPRI)))
        return 0;

    if (sa->unit->accept) {
        accept_connections(sa, fd);
        return 0;
    }

    /* Accept=no: the service inherits the listening socket(s) and accepts itself. Stop
     * watching them until it is gone again, then start it. */
    fprintf(stderr, "[socket_activation] Activity on %s\n", sa->unit->name);
    if (sa->service) {
        set_service_sockets_enabled(sa->service, 0);
        if (!service_manager_is_busy(sa->service))
            activate_matching_service(sa);
    } else {
        sd_event_source_set_enabled(sa->event_source, SD_EVENT_OFF);
        fprintf(stderr, "[socket_activation] No matching service for socket %s\n", sa->unit->name);
    }
    return 0;
}

static int bind_unix_socket(Unit *u) {
    if (validate_unix_socket_path(u) < 0)
        return -1;

    if (unlink(u->listen_stream) == 0) {
        fprintf(stderr, "[socket_activation] Removed stale socket path %s\n", u->listen_stream);
    } else if (errno != ENOENT) {
        fprintf(stderr, "[socket_activation] Failed to remove stale socket path %s: %s\n",
                u->listen_stream, strerror(errno));
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        fprintf(stderr, "[socket_activation] socket(AF_UNIX) failed for %s: %s\n",
                u->name, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, u->listen_stream, sizeof(addr.sun_path) - 1);

    socklen_t addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1);
    if (bind(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        fprintf(stderr, "[socket_activation] bind(%s) failed for %s: %s\n",
                u->listen_stream, u->name, strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

static int bind_inet_socket(Unit *u) {
    struct sockaddr_in addr;
    if (parse_listen_stream_inet(u->listen_stream, &addr) < 0)
        return -1;

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        fprintf(stderr, "[socket_activation] socket(AF_INET) failed for %s: %s\n",
                u->name, strerror(errno));
        return -1;
    }

    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
        fprintf(stderr, "[socket_activation] setsockopt(SO_REUSEADDR) failed for %s: %s\n",
                u->name, strerror(errno));
        close(fd);
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[socket_activation] bind(%s) failed for %s: %s\n",
                u->listen_stream, u->name, strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

int socket_activation_start(sd_event *event, Unit *units, size_t unit_count) {
    if (!event || !units) {
        fprintf(stderr, "[socket_activation] Invalid start arguments: event=%p units=%p count=%zu\n",
                (void *)event, (void *)units, unit_count);
        return -1;
    }

    const CoreinitdConfig *config = coreinitd_config_get();
    all_units = units;
    unit_total = unit_count;
    event_for_timers = event;
    service_manager_set_fd_provider(provide_fds);
    spawn_set_stdio_provider(connection_fd_for);
    service_manager_set_observer(on_service_event, NULL);

    fprintf(stderr, "[socket_activation] Scanning %zu loaded unit(s) for socket activation\n",
            unit_count);

    for (size_t i = 0; i < unit_count; i++) {
        Unit *u = &units[i];
        if (u->type != UNIT_SOCKET) continue;
        if (socket_count >= config->max_sockets) {
            fprintf(stderr, "[socket_activation] Socket limit reached (%zu)\n", config->max_sockets);
            break;
        }

        fprintf(stderr, "[socket_activation] Preparing socket unit %s ListenStream='%s' Accept=%s\n",
                u->name, u->listen_stream, u->accept ? "yes" : "no");

        if (strlen(u->listen_stream) == 0) {
            fprintf(stderr, "[socket_activation] Socket unit %s has no ListenStream, skipping\n", u->name);
            continue;
        }

        /* ExecStartPre= of a socket unit runs once, before the socket is created. It blocks
         * startup while it runs (this happens before the event loop serves anything). */
        if (u->exec_start_pre.count > 0 &&
            exec_run_list(u, &u->exec_start_pre, "ExecStartPre", 90, 1, NULL) > 0) {
            fprintf(stderr, "[socket_activation] ExecStartPre of %s failed; not listening\n", u->name);
            continue;
        }

        if (expand_listen_stream(u) < 0)
            continue;

        if (is_unix_path(u->listen_stream) && ensure_parent_dir(u) < 0)
            continue;

        SocketActivationKind kind = is_unix_path(u->listen_stream)
            ? SOCKET_KIND_UNIX_STREAM
            : SOCKET_KIND_INET_STREAM;
        int fd = (kind == SOCKET_KIND_UNIX_STREAM) ? bind_unix_socket(u) : bind_inet_socket(u);
        if (fd < 0)
            continue;

        if (listen(fd, SOMAXCONN) < 0) {
            fprintf(stderr, "[socket_activation] listen(%s) failed for %s: %s\n",
                    u->listen_stream, u->name, strerror(errno));
            close(fd);
            if (kind == SOCKET_KIND_UNIX_STREAM)
                unlink(u->listen_stream);
            continue;
        }

        if (make_socket_nonblocking(fd) < 0) {
            fprintf(stderr, "[socket_activation] fcntl(O_NONBLOCK) failed for %s: %s\n",
                    u->name, strerror(errno));
            close(fd);
            if (kind == SOCKET_KIND_UNIX_STREAM)
                unlink(u->listen_stream);
            continue;
        }

        sockets[socket_count].fd = fd;
        sockets[socket_count].unit = u;
        sockets[socket_count].kind = kind;
        sockets[socket_count].event_source = NULL;
        sockets[socket_count].rearm_timer = NULL;
        sockets[socket_count].service = find_matching_service(u, units, unit_count);
        if (u->file_descriptor_name[0]) {
            snprintf(sockets[socket_count].fd_name, sizeof(sockets[socket_count].fd_name), "%s", u->file_descriptor_name);
        } else {
            const char *base = unit_basename(u->name);
            snprintf(sockets[socket_count].fd_name, sizeof(sockets[socket_count].fd_name), "%s", base);
            char *ext = strrchr(sockets[socket_count].fd_name, '.');
            if (ext)
                *ext = '\0';
        }

        int r = sd_event_add_io(event, &sockets[socket_count].event_source,
                                fd, EPOLLIN, on_socket_event, &sockets[socket_count]);
        if (r < 0) {
            fprintf(stderr, "[socket_activation] Failed to add socket event source for %s fd=%d: %s\n",
                    u->name, fd, strerror(-r));
            close(fd);
            if (kind == SOCKET_KIND_UNIX_STREAM)
                unlink(u->listen_stream);
            sockets[socket_count].fd = -1;
            sockets[socket_count].unit = NULL;
            continue;
        }

        fprintf(stderr, "[socket_activation] Listening on %s socket %s (%s, fd=%d)\n",
                kind == SOCKET_KIND_UNIX_STREAM ? "UNIX" : "IPv4",
                u->listen_stream, u->name, fd);
        socket_count++;

        /* The socket is listening: now run ExecStartPost= (e.g. set-environment). */
        exec_run_start_post(u);
    }

    fprintf(stderr, "[socket_activation] Initialized %zu socket listener(s)\n", socket_count);
    return 0;
}

int socket_activation_is_listening(const Unit *unit) {
    for (size_t i = 0; i < socket_count; i++) {
        if (sockets[i].unit == unit && sockets[i].fd >= 0)
            return 1;
    }
    return 0;
}

void socket_activation_stop(void) {
    fprintf(stderr, "[socket_activation] Stopping %zu socket listener(s)\n", socket_count);

    for (size_t i = 0; i < socket_count; i++) {
        const char *path = sockets[i].unit ? sockets[i].unit->listen_stream : NULL;
        SocketActivationKind kind = sockets[i].kind;
        if (sockets[i].rearm_timer)
            sockets[i].rearm_timer = sd_event_source_unref(sockets[i].rearm_timer);
        if (sockets[i].event_source)
            sockets[i].event_source = sd_event_source_unref(sockets[i].event_source);
        if (sockets[i].fd >= 0) {
            close(sockets[i].fd);
            sockets[i].fd = -1;
        }
        if (kind == SOCKET_KIND_UNIX_STREAM && path && path[0]) {
            if (unlink(path) == 0) {
                fprintf(stderr, "[socket_activation] Removed socket path %s\n", path);
            } else if (errno != ENOENT) {
                fprintf(stderr, "[socket_activation] Failed to remove socket path %s: %s\n",
                        path, strerror(errno));
            }
        }
        if (sockets[i].unit && sockets[i].unit->exec_stop_post.count > 0)
            exec_run_list(sockets[i].unit, &sockets[i].unit->exec_stop_post, "ExecStopPost", 10, 0, NULL);
        sockets[i].unit = NULL;
    }
    while (instances) {
        AcceptInstance *inst = instances;
        close_instance_fd(inst);
        inst->unit->instance = 1;                  /* the registry may reclaim the slot */
        service_manager_free_instance(inst->unit);  /* fails while still running: the final cleanup kills it */
        free_instance(inst);
    }
    if (sweep_source)
        sweep_source = sd_event_source_unref(sweep_source);
    socket_count = 0;
    service_manager_set_fd_provider(NULL);
    spawn_set_stdio_provider(NULL);
    event_for_timers = NULL;
    all_units = NULL;
    unit_total = 0;
}
