#ifndef COREINITD_SOCKET_ACTIVATION_H
#define COREINITD_SOCKET_ACTIVATION_H

#include <systemd/sd-event.h>
#include "unit_loader.h"

typedef enum {
    SOCKET_KIND_UNIX_STREAM,
    SOCKET_KIND_INET_STREAM
} SocketActivationKind;

typedef struct {
    int fd;
    Unit *unit;
    SocketActivationKind kind;
    sd_event_source *event_source;
    Unit *service;                  /* service this socket activates (NULL: none found) */
    char fd_name[64];               /* LISTEN_FDNAMES entry */
    sd_event_source *rearm_timer;   /* delayed re-arm after a failed start */
} SocketActivation;

int socket_activation_start(sd_event *event, Unit *units, size_t unit_count);
void socket_activation_stop(void);

/* 1 if `unit` currently has an open listening socket. */
int socket_activation_is_listening(const Unit *unit);

#endif
