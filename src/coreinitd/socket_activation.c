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
#include <netinet/tcp.h>
#include <linux/netlink.h>
#include <pwd.h>
#include <grp.h>
#include <strings.h>
#include <stdint.h>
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

static int can_accept(const SocketActivation *sa);

static int is_unix_path(const char *listen_stream) {
    return listen_stream && listen_stream[0] == '/';
}

/* Expand %t, %h, ... in a Listen*= value before it is used as a path or address. */
static int expand_address(const Unit *u, const char *in, char *out, size_t len) {
    if (!strchr(in, '%')) {
        if (snprintf(out, len, "%s", in) >= (int)len)
            return -1;
        return 0;
    }
    if (expand_specifiers(in, out, len, u->name) != 0) {
        fprintf(stderr, "[socket_activation] Cannot expand specifiers in '%s' of %s\n", in, u->name);
        return -1;
    }
    return 0;
}

/* Create missing parent directories of a UNIX socket / FIFO path; the last one gets DirectoryMode=. */
static int ensure_parent_dir(const Unit *u, const char *path) {
    char dir[512];
    if (snprintf(dir, sizeof(dir), "%s", path) >= (int)sizeof(dir))
        return -1;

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

static int validate_unix_socket_path(const Unit *u, const char *path) {
    size_t len = strlen(path);

    if (!is_unix_path(path))
        return -1;

    if (len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr,
                "[socket_activation] %s: socket path is too long (%zu >= %zu): %s\n",
                u->name, len, sizeof(((struct sockaddr_un *)0)->sun_path), path);
        return -1;
    }

    return 0;
}

/* "PORT" (dual stack, or IPv4 when IPv6 is unavailable), "HOST:PORT", ":PORT", "*:PORT" (IPv4) and
 * "[IPV6]:PORT". */
static int parse_inet_address(const char *text, struct sockaddr_storage *ss, socklen_t *slen) {
    char endpoint[256];
    char host[64] = "";
    const char *port_str;
    int v6 = 0, bare = 0;

    if (snprintf(endpoint, sizeof(endpoint), "%s", text) >= (int)sizeof(endpoint)) {
        fprintf(stderr, "[socket_activation] Listen address '%s' is too long\n", text);
        return -1;
    }

    if (endpoint[0] == '[') {
        char *close_br = strchr(endpoint, ']');
        if (!close_br || close_br[1] != ':' || (size_t)(close_br - endpoint - 1) >= sizeof(host)) {
            fprintf(stderr, "[socket_activation] Invalid IPv6 address in '%s'\n", text);
            return -1;
        }
        memcpy(host, endpoint + 1, (size_t)(close_br - endpoint - 1));
        host[close_br - endpoint - 1] = '\0';
        port_str = close_br + 2;
        v6 = 1;
    } else if (strchr(endpoint, ':')) {
        char *colon = strrchr(endpoint, ':');
        *colon = '\0';
        if (strlen(endpoint) >= sizeof(host)) {
            fprintf(stderr, "[socket_activation] Address too long in '%s'\n", text);
            return -1;
        }
        snprintf(host, sizeof(host), "%.*s", (int)sizeof(host) - 1, endpoint);
        port_str = colon + 1;
    } else {
        port_str = endpoint;
        bare = 1;
        if (!*port_str || strspn(port_str, "0123456789") != strlen(port_str)) {
            fprintf(stderr, "[socket_activation] Listen address '%s' is neither a UNIX path, a port nor host:port\n", text);
            return -1;
        }
    }

    char *end = NULL;
    unsigned long port = strtoul(port_str, &end, 10);
    if (!port_str[0] || (end && *end) || port == 0 || port > 65535) {
        fprintf(stderr, "[socket_activation] Invalid port in '%s'\n", text);
        return -1;
    }

    memset(ss, 0, sizeof(*ss));
    if (bare || v6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)ss;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons((uint16_t)port);
        a->sin6_addr = in6addr_any;
        if (v6 && host[0] && strcmp(host, "::") != 0 && strcmp(host, "*") != 0 &&
            inet_pton(AF_INET6, host, &a->sin6_addr) != 1) {
            fprintf(stderr, "[socket_activation] Invalid IPv6 address in '%s'\n", text);
            return -1;
        }
        *slen = sizeof(*a);
        return 0;
    }

    struct sockaddr_in *a = (struct sockaddr_in *)ss;
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    if (!host[0] || strcmp(host, "0.0.0.0") == 0 || strcmp(host, "*") == 0)
        a->sin_addr.s_addr = INADDR_ANY;
    else if (inet_pton(AF_INET, host, &a->sin_addr) != 1) {
        fprintf(stderr, "[socket_activation] Invalid IPv4 address in '%s'\n", text);
        return -1;
    }
    *slen = sizeof(*a);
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
    char source[64];            /* peer address (TCP) or "uid:N" (UNIX), for MaxConnectionsPerSource= */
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

/* Identify who connected: the IP address for TCP, the uid for UNIX sockets. */
static void peer_source(int client, char *out, size_t len) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    out[0] = '\0';
    if (getpeername(client, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, out, (socklen_t)len);
        else if (ss.ss_family == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, out, (socklen_t)len);
        else if (ss.ss_family == AF_UNIX) {
            struct ucred cred;
            socklen_t cl = sizeof(cred);
            if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &cl) == 0)
                snprintf(out, len, "uid:%u", (unsigned)cred.uid);
        }
    }
}

static int instances_from_source(const SocketActivation *sa, const char *source) {
    int n = 0;
    for (AcceptInstance *i = instances; i; i = i->next)
        if (i->sa == sa && !i->dead && strcmp(i->source, source) == 0)
            n++;
    return n;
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

        char source[64];
        peer_source(client, source, sizeof(source));
        if (sa->unit->max_connections_per_source > 0 && source[0] &&
            instances_from_source(sa, source) >= sa->unit->max_connections_per_source) {
            fprintf(stderr, "[socket_activation] %s: MaxConnectionsPerSource=%d reached for %s; closing the connection\n",
                    sa->unit->name, sa->unit->max_connections_per_source, source);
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
        snprintf(inst->source, sizeof(inst->source), "%s", source);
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
        if (sockets[i].service == service && sockets[i].fd >= 0 && !can_accept(&sockets[i]))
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

    if (can_accept(sa)) {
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

/* Options shared by network sockets; failures are warnings (Transparent= needs CAP_NET_ADMIN, ...). */
static void set_flag_option(int fd, int level, int opt, const char *name, const Unit *u) {
    int yes = 1;
    if (setsockopt(fd, level, opt, &yes, sizeof(yes)) < 0)
        fprintf(stderr, "[socket_activation] %s: %s failed: %s\n", u->name, name, strerror(errno));
}

static void apply_inet_options(int fd, const Unit *u, int family, int stream) {
    set_flag_option(fd, SOL_SOCKET, SO_REUSEADDR, "SO_REUSEADDR", u);
    if (u->keep_alive && stream)
        set_flag_option(fd, SOL_SOCKET, SO_KEEPALIVE, "KeepAlive=", u);
    if (u->no_delay && stream)
        set_flag_option(fd, IPPROTO_TCP, TCP_NODELAY, "NoDelay=", u);
    if (u->reuse_port)
        set_flag_option(fd, SOL_SOCKET, SO_REUSEPORT, "ReusePort=", u);
    if (u->free_bind)
        set_flag_option(fd, family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP,
                        family == AF_INET6 ? IPV6_FREEBIND : IP_FREEBIND, "FreeBind=", u);
    if (u->transparent)
        set_flag_option(fd, family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP,
                        family == AF_INET6 ? IPV6_TRANSPARENT : IP_TRANSPARENT, "Transparent=", u);
    if (family == AF_INET6 && u->bind_ipv6_only[0] && strcasecmp(u->bind_ipv6_only, "default") != 0) {
        int only = strcasecmp(u->bind_ipv6_only, "ipv6-only") == 0;
        if (!only && strcasecmp(u->bind_ipv6_only, "both") != 0)
            fprintf(stderr, "[socket_activation] %s: ignoring invalid BindIPv6Only=%s\n", u->name, u->bind_ipv6_only);
        else if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) < 0)
            fprintf(stderr, "[socket_activation] %s: IPV6_V6ONLY failed: %s\n", u->name, strerror(errno));
    }
}

/* SocketMode=, SocketUser=, SocketGroup= on a socket file or FIFO. */
static int apply_path_permissions(const Unit *u, const char *path) {
    if (u->socket_mode[0]) {
        char *end = NULL;
        long mode = strtol(u->socket_mode, &end, 8);
        if (!end || *end || mode < 0 || mode > 07777) {
            fprintf(stderr, "[socket_activation] %s: invalid SocketMode=%s\n", u->name, u->socket_mode);
            return -1;
        }
        if (chmod(path, (mode_t)mode) < 0) {
            fprintf(stderr, "[socket_activation] %s: chmod(%s) failed: %s\n", u->name, path, strerror(errno));
            return -1;
        }
    }
    if (u->socket_user[0] || u->socket_group[0]) {
        uid_t uid = (uid_t)-1;
        gid_t gid = (gid_t)-1;
        if (u->socket_user[0]) {
            char *end = NULL;
            unsigned long n = strtoul(u->socket_user, &end, 10);
            struct passwd *pw;
            if (*u->socket_user && !*end)
                uid = (uid_t)n;
            else if ((pw = getpwnam(u->socket_user)))
                uid = pw->pw_uid;
            else {
                fprintf(stderr, "[socket_activation] %s: unknown SocketUser=%s\n", u->name, u->socket_user);
                return -1;
            }
        }
        if (u->socket_group[0]) {
            char *end = NULL;
            unsigned long n = strtoul(u->socket_group, &end, 10);
            struct group *gr;
            if (*u->socket_group && !*end)
                gid = (gid_t)n;
            else if ((gr = getgrnam(u->socket_group)))
                gid = gr->gr_gid;
            else {
                fprintf(stderr, "[socket_activation] %s: unknown SocketGroup=%s\n", u->name, u->socket_group);
                return -1;
            }
        }
        if (chown(path, uid, gid) < 0) {
            fprintf(stderr, "[socket_activation] %s: chown(%s) failed: %s\n", u->name, path, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int bind_unix_socket(const Unit *u, const char *path, int type) {
    if (validate_unix_socket_path(u, path) < 0)
        return -1;

    if (unlink(path) == 0) {
        fprintf(stderr, "[socket_activation] Removed stale socket path %s\n", path);
    } else if (errno != ENOENT) {
        fprintf(stderr, "[socket_activation] Failed to remove stale socket path %s: %s\n", path, strerror(errno));
        return -1;
    }

    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        fprintf(stderr, "[socket_activation] socket(AF_UNIX) failed for %s: %s\n", u->name, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    socklen_t addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1);
    if (bind(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        fprintf(stderr, "[socket_activation] bind(%s) failed for %s: %s\n", path, u->name, strerror(errno));
        close(fd);
        return -1;
    }
    if (u->pass_credentials)
        set_flag_option(fd, SOL_SOCKET, SO_PASSCRED, "PassCredentials=", u);

    if (apply_path_permissions(u, path) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static int bind_inet_socket(const Unit *u, const char *text, int type) {
    struct sockaddr_storage ss;
    socklen_t slen;
    if (parse_inet_address(text, &ss, &slen) < 0)
        return -1;

    int fd = socket(ss.ss_family, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0 && ss.ss_family == AF_INET6 && (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT) &&
        ((struct sockaddr_in6 *)&ss)->sin6_port && IN6_IS_ADDR_UNSPECIFIED(&((struct sockaddr_in6 *)&ss)->sin6_addr)) {
        /* no IPv6 in this kernel/container: a bare port falls back to IPv4 */
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;
        uint16_t port = ((struct sockaddr_in6 *)&ss)->sin6_port;
        memset(&ss, 0, sizeof(ss));
        a->sin_family = AF_INET;
        a->sin_port = port;
        a->sin_addr.s_addr = INADDR_ANY;
        slen = sizeof(*a);
        fd = socket(AF_INET, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    }
    if (fd < 0) {
        fprintf(stderr, "[socket_activation] socket() failed for %s (%s): %s\n", u->name, text, strerror(errno));
        return -1;
    }

    apply_inet_options(fd, u, ss.ss_family, type == SOCK_STREAM);

    if (bind(fd, (struct sockaddr *)&ss, slen) < 0) {
        fprintf(stderr, "[socket_activation] bind(%s) failed for %s: %s\n", text, u->name, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int open_fifo(const Unit *u, const char *path) {
    if (validate_unix_socket_path(u, path) < 0)
        return -1;
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISFIFO(st.st_mode)) {
            fprintf(stderr, "[socket_activation] %s: %s exists and is not a FIFO\n", u->name, path);
            return -1;
        }
    } else if (mkfifo(path, 0666) < 0) {
        fprintf(stderr, "[socket_activation] mkfifo(%s) failed for %s: %s\n", path, u->name, strerror(errno));
        return -1;
    }
    if (apply_path_permissions(u, path) < 0)
        return -1;
    /* O_RDWR: the FIFO never reports EOF when the last writer goes away */
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        fprintf(stderr, "[socket_activation] open(%s) failed for %s: %s\n", path, u->name, strerror(errno));
    return fd;
}

static const struct { const char *name; int family; } netlink_families[] = {
    { "route", NETLINK_ROUTE }, { "firewall", NETLINK_FIREWALL }, { "inet-diag", NETLINK_SOCK_DIAG },
    { "nflog", NETLINK_NFLOG }, { "xfrm", NETLINK_XFRM }, { "selinux", NETLINK_SELINUX },
    { "iscsi", NETLINK_ISCSI }, { "audit", NETLINK_AUDIT }, { "fib-lookup", NETLINK_FIB_LOOKUP },
    { "connector", NETLINK_CONNECTOR }, { "netfilter", NETLINK_NETFILTER }, { "ip6-fw", NETLINK_IP6_FW },
    { "dnrtmsg", NETLINK_DNRTMSG }, { "kobject-uevent", NETLINK_KOBJECT_UEVENT },
    { "generic", NETLINK_GENERIC }, { "scsitransport", NETLINK_SCSITRANSPORT }, { "rdma", NETLINK_RDMA },
};

/* "FAMILY [GROUP]", e.g. "route 1" or "kobject-uevent 1". */
static int open_netlink(const Unit *u, const char *text) {
    char name[32] = "";
    unsigned long group = 0;
    int n = sscanf(text, "%31s %lu", name, &group);
    if (n < 1) {
        fprintf(stderr, "[socket_activation] %s: invalid ListenNetlink=%s\n", u->name, text);
        return -1;
    }
    int family = -1;
    for (size_t i = 0; i < sizeof(netlink_families) / sizeof(netlink_families[0]); i++)
        if (strcasecmp(name, netlink_families[i].name) == 0)
            family = netlink_families[i].family;
    if (family < 0) {
        fprintf(stderr, "[socket_activation] %s: unknown netlink family '%s'\n", u->name, name);
        return -1;
    }
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, family);
    if (fd < 0) {
        fprintf(stderr, "[socket_activation] socket(AF_NETLINK, %s) failed for %s: %s\n", name, u->name, strerror(errno));
        return -1;
    }
    struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = (uint32_t)group };
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        fprintf(stderr, "[socket_activation] bind(netlink %s) failed for %s: %s\n", text, u->name, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* Create one listener of `u` from its tagged Listen*= value. Fills sa->kind and sa->address. */
static int open_listener(const Unit *u, const char *tagged, SocketActivation *sa) {
    char kind = tagged[0];
    if (kind == '\0' || tagged[1] != ':')
        return -1;
    if (expand_address(u, tagged + 2, sa->address, sizeof(sa->address)) < 0)
        return -1;
    const char *addr = sa->address;
    sa->path_based = 0;
    sa->remove_node = 0;
    int fd = -1;
    int backlog = u->backlog > 0 ? u->backlog : SOMAXCONN;

    switch (kind) {
    case 'S':
    case 'Q':
        if (is_unix_path(addr)) {
            sa->kind = kind == 'S' ? SOCKET_KIND_UNIX_STREAM : SOCKET_KIND_UNIX_SEQPACKET;
            sa->path_based = 1;
            sa->remove_node = 1;
            if (ensure_parent_dir(u, addr) < 0)
                return -1;
            fd = bind_unix_socket(u, addr, kind == 'S' ? SOCK_STREAM : SOCK_SEQPACKET);
        } else if (kind == 'S') {
            sa->kind = SOCKET_KIND_INET_STREAM;
            fd = bind_inet_socket(u, addr, SOCK_STREAM);
        } else {
            fprintf(stderr, "[socket_activation] %s: ListenSequentialPacket= needs a UNIX path, got '%s'\n", u->name, addr);
            return -1;
        }
        if (fd >= 0 && listen(fd, backlog) < 0) {
            fprintf(stderr, "[socket_activation] listen(%s) failed for %s: %s\n", addr, u->name, strerror(errno));
            close(fd);
            if (sa->path_based)
                unlink(addr);
            return -1;
        }
        break;
    case 'D':
        sa->kind = SOCKET_KIND_DGRAM;
        if (is_unix_path(addr)) {
            sa->path_based = 1;
            sa->remove_node = 1;
            if (ensure_parent_dir(u, addr) < 0)
                return -1;
            fd = bind_unix_socket(u, addr, SOCK_DGRAM);
        } else
            fd = bind_inet_socket(u, addr, SOCK_DGRAM);
        break;
    case 'F':
        sa->kind = SOCKET_KIND_FIFO;
        sa->path_based = 1;
        sa->remove_node = u->remove_on_stop;
        if (!is_unix_path(addr) || ensure_parent_dir(u, addr) < 0) {
            fprintf(stderr, "[socket_activation] %s: ListenFIFO= needs an absolute path, got '%s'\n", u->name, addr);
            return -1;
        }
        fd = open_fifo(u, addr);
        break;
    case 'N':
        sa->kind = SOCKET_KIND_NETLINK;
        fd = open_netlink(u, addr);
        break;
    default:
        return -1;
    }
    return fd;
}

static int can_accept(const SocketActivation *sa) {
    return sa->unit->accept && (sa->kind == SOCKET_KIND_UNIX_STREAM || sa->kind == SOCKET_KIND_INET_STREAM ||
                                sa->kind == SOCKET_KIND_UNIX_SEQPACKET);
}

static const char *kind_name(const SocketActivation *sa) {
    switch (sa->kind) {
    case SOCKET_KIND_UNIX_STREAM:    return "UNIX";
    case SOCKET_KIND_INET_STREAM:    return sa->address[0] == '[' || strspn(sa->address, "0123456789") == strlen(sa->address) ? "IPv6" : "IPv4";
    case SOCKET_KIND_UNIX_SEQPACKET: return "UNIX sequential packet";
    case SOCKET_KIND_DGRAM:          return "datagram";
    case SOCKET_KIND_FIFO:           return "FIFO";
    case SOCKET_KIND_NETLINK:        return "netlink";
    }
    return "?";
}

/* Symlinks= point at the first path based listener of the unit. */
static void create_symlinks(const Unit *u, const char *target) {
    for (size_t i = 0; i < u->symlinks.count; i++) {
        char link[UNIT_VALUE_LEN];
        if (expand_address(u, u->symlinks.values[i], link, sizeof(link)) < 0)
            continue;
        unlink(link);
        if (symlink(target, link) < 0)
            fprintf(stderr, "[socket_activation] %s: symlink(%s -> %s) failed: %s\n", u->name, link, target, strerror(errno));
        else
            fprintf(stderr, "[socket_activation] Created symlink %s -> %s\n", link, target);
    }
}

static void remove_symlinks(const Unit *u) {
    for (size_t i = 0; i < u->symlinks.count; i++) {
        char link[UNIT_VALUE_LEN];
        if (expand_address(u, u->symlinks.values[i], link, sizeof(link)) == 0 && unlink(link) == 0)
            fprintf(stderr, "[socket_activation] Removed symlink %s\n", link);
    }
}

static int socket_slot(void) {
    for (size_t i = 0; i < socket_count; i++)
        if (!sockets[i].unit)
            return (int)i;
    return -1;
}

/* Open the listeners of one socket unit. Returns the number that are now listening. */
int socket_activation_start_unit(Unit *u) {
    const CoreinitdConfig *config = coreinitd_config_get();
    if (!u || u->type != UNIT_SOCKET || !event_for_timers)
        return 0;
    if (socket_activation_is_listening(u))
        return 0;

    fprintf(stderr, "[socket_activation] Preparing socket unit %s (%zu listener(s)) Accept=%s\n",
            u->name, u->listens.count, u->accept ? "yes" : "no");

    if (u->listens.count == 0) {
        fprintf(stderr, "[socket_activation] Socket unit %s has no Listen*= address, skipping\n", u->name);
        return 0;
    }

    /* ExecStartPre= of a socket unit runs once, before the socket is created. It blocks
     * the event loop while it runs. */
    if (u->exec_start_pre.count > 0 &&
        exec_run_list(u, &u->exec_start_pre, "ExecStartPre", 90, 1, NULL) > 0) {
        fprintf(stderr, "[socket_activation] ExecStartPre of %s failed; not listening\n", u->name);
        return 0;
    }

    Unit *service = find_matching_service(u, all_units, unit_total);
    char fd_name[64];
    if (u->file_descriptor_name[0]) {
        snprintf(fd_name, sizeof(fd_name), "%s", u->file_descriptor_name);
    } else {
        snprintf(fd_name, sizeof(fd_name), "%s", unit_basename(u->name));
        char *ext = strrchr(fd_name, '.');
        if (ext)
            *ext = '\0';
    }

    int listening = 0;
    char first_path[256] = "";
    for (size_t k = 0; k < u->listens.count; k++) {
        int slot = socket_slot();
        if (slot < 0) {
            if (socket_count >= config->max_sockets || socket_count >= COREINITD_MAX_SOCKETS_CAPACITY) {
                fprintf(stderr, "[socket_activation] Socket limit reached (%zu)\n", config->max_sockets);
                break;
            }
            slot = (int)socket_count;
        }
        SocketActivation *sa = &sockets[slot];
        memset(sa, 0, sizeof(*sa));
        sa->fd = -1;
        sa->unit = u;

        int fd = open_listener(u, u->listens.values[k], sa);
        if (fd < 0) {
            sa->unit = NULL;
            continue;
        }
        sa->fd = fd;
        sa->service = service;
        snprintf(sa->fd_name, sizeof(sa->fd_name), "%s", fd_name);
        if (u->accept && !can_accept(sa))
            fprintf(stderr, "[socket_activation] %s: Accept=yes only applies to stream and sequential packet "
                            "sockets; %s is activated normally\n", u->name, sa->address);

        int r = sd_event_add_io(event_for_timers, &sa->event_source, fd, EPOLLIN, on_socket_event, sa);
        if (r < 0) {
            fprintf(stderr, "[socket_activation] Failed to add socket event source for %s fd=%d: %s\n",
                    u->name, fd, strerror(-r));
            close(fd);
            if (sa->path_based && sa->remove_node)
                unlink(sa->address);
            sa->fd = -1;
            sa->unit = NULL;
            continue;
        }

        fprintf(stderr, "[socket_activation] Listening on %s socket %s (%s, fd=%d)\n",
                kind_name(sa), sa->address, u->name, fd);
        if (sa->path_based && !first_path[0])
            snprintf(first_path, sizeof(first_path), "%s", sa->address);
        if ((size_t)slot == socket_count)
            socket_count++;
        listening++;
    }

    if (!listening)
        return 0;
    if (first_path[0])
        create_symlinks(u, first_path);

    /* The socket is listening: now run ExecStartPost= (e.g. set-environment). */
    exec_run_start_post(u);
    return listening;
}

/* Close the listeners of one socket unit (ExecStopPost=, symlinks). Returns how many were closed. */
int socket_activation_stop_unit(Unit *u) {
    int closed = 0;
    for (size_t i = 0; u && i < socket_count; i++) {
        SocketActivation *sa = &sockets[i];
        if (sa->unit != u)
            continue;
        if (sa->rearm_timer)
            sa->rearm_timer = sd_event_source_unref(sa->rearm_timer);
        if (sa->event_source)
            sa->event_source = sd_event_source_unref(sa->event_source);
        if (sa->fd >= 0)
            close(sa->fd);
        if (sa->path_based && sa->remove_node && sa->address[0] && unlink(sa->address) == 0)
            fprintf(stderr, "[socket_activation] Removed socket path %s\n", sa->address);
        memset(sa, 0, sizeof(*sa));
        sa->fd = -1;
        closed++;
    }
    if (closed) {
        if (u->remove_on_stop)
            remove_symlinks(u);
        if (u->exec_stop_post.count > 0)
            exec_run_list(u, &u->exec_stop_post, "ExecStopPost", 10, 0, NULL);
        fprintf(stderr, "[socket_activation] Stopped %s (%d listener(s))\n", u->name, closed);
    }
    return closed;
}

int socket_activation_start(sd_event *event, Unit *units, size_t unit_count) {
    if (!event || !units) {
        fprintf(stderr, "[socket_activation] Invalid start arguments: event=%p units=%p count=%zu\n",
                (void *)event, (void *)units, unit_count);
        return -1;
    }

    all_units = units;
    unit_total = unit_count;
    event_for_timers = event;
    service_manager_set_fd_provider(provide_fds);
    spawn_set_stdio_provider(connection_fd_for);
    service_manager_set_observer(on_service_event, NULL);

    fprintf(stderr, "[socket_activation] Scanning %zu loaded unit(s) for socket activation\n",
            unit_count);

    for (size_t i = 0; i < unit_count; i++)
        if (units[i].name[0] && units[i].type == UNIT_SOCKET)
            socket_activation_start_unit(&units[i]);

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

const char *socket_activation_first_address(const Unit *unit) {
    for (size_t i = 0; i < socket_count; i++)
        if (sockets[i].unit == unit && sockets[i].fd >= 0)
            return sockets[i].address;
    return NULL;
}

void socket_activation_stop(void) {
    fprintf(stderr, "[socket_activation] Stopping %zu socket listener(s)\n", socket_count);

    for (size_t i = 0; i < socket_count; i++) {
        Unit *u = sockets[i].unit;
        if (sockets[i].rearm_timer)
            sockets[i].rearm_timer = sd_event_source_unref(sockets[i].rearm_timer);
        if (sockets[i].event_source)
            sockets[i].event_source = sd_event_source_unref(sockets[i].event_source);
        if (sockets[i].fd >= 0) {
            close(sockets[i].fd);
            sockets[i].fd = -1;
        }
        if (sockets[i].path_based && sockets[i].remove_node && sockets[i].address[0]) {
            if (unlink(sockets[i].address) == 0) {
                fprintf(stderr, "[socket_activation] Removed socket path %s\n", sockets[i].address);
            } else if (errno != ENOENT) {
                fprintf(stderr, "[socket_activation] Failed to remove socket path %s: %s\n",
                        sockets[i].address, strerror(errno));
            }
        }
        sockets[i].unit = NULL;

        /* once per unit, after its last listener */
        int last = 1;
        for (size_t j = i + 1; j < socket_count; j++)
            if (sockets[j].unit == u)
                last = 0;
        if (u && last) {
            if (u->remove_on_stop)
                remove_symlinks(u);
            if (u->exec_stop_post.count > 0)
                exec_run_list(u, &u->exec_stop_post, "ExecStopPost", 10, 0, NULL);
        }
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
