#ifndef COREINITD_SOCKET_ACTIVATION_H
#define COREINITD_SOCKET_ACTIVATION_H

#include <systemd/sd-event.h>
#include "unit_loader.h"

typedef enum {
    SOCKET_KIND_UNIX_STREAM,
    SOCKET_KIND_INET_STREAM,        /* TCP over IPv4 or IPv6 */
    SOCKET_KIND_UNIX_SEQPACKET,
    SOCKET_KIND_DGRAM,              /* UNIX or UDP */
    SOCKET_KIND_FIFO,
    SOCKET_KIND_NETLINK
} SocketActivationKind;

typedef struct {
    int fd;
    Unit *unit;
    SocketActivationKind kind;
    sd_event_source *event_source;
    Unit *service;                  /* service this socket activates (NULL: none found) */
    char fd_name[64];               /* LISTEN_FDNAMES entry */
    sd_event_source *rearm_timer;   /* delayed re-arm after a failed start */
    char address[256];              /* the expanded Listen*= value */
    int path_based;                 /* address is a file system path */
    int remove_node;                /* unlink the path when the socket is closed */
} SocketActivation;

int socket_activation_start(sd_event *event, Unit *units, size_t unit_count);
void socket_activation_stop(void);

/* Per-unit control (runtime start/stop of a .socket and unit reload). start returns the number of
 * listeners opened, stop the number closed. */
int socket_activation_start_unit(Unit *unit);
int socket_activation_stop_unit(Unit *unit);

/* The address of the first open listener of `unit` (NULL if none). */
const char *socket_activation_first_address(const Unit *unit);

/* 1 if `unit` currently has an open listening socket. */
int socket_activation_is_listening(const Unit *unit);

#endif
