#define _GNU_SOURCE
#include "notify.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <systemd/sd-event.h>
#include "event_loop.h"
#include "service_manager.h"

static int notify_fd = -1;
static sd_event_source *notify_source = NULL;
static char notify_path[64];

static int on_notify(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)s; (void)revents; (void)userdata;

    for (int n = 0; n < 64; n++) {          /* bounded drain; level-triggered, so the rest comes next time */
        char buf[4096];
        union {
            struct cmsghdr align;
            char bytes[CMSG_SPACE(sizeof(struct ucred))];
        } control;
        struct iovec iov = { buf, sizeof(buf) - 1 };
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                              .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes) };

        ssize_t len = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (len < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                perror("[notify] recvmsg");
            return 0;
        }
        if (msg.msg_flags & MSG_TRUNC)
            continue;                         /* oversized: ignore */

        pid_t sender = -1;
        uid_t sender_uid = (uid_t)-1;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
                c->cmsg_len == CMSG_LEN(sizeof(struct ucred))) {
                struct ucred uc;
                memcpy(&uc, CMSG_DATA(c), sizeof(uc));
                sender = uc.pid;
                sender_uid = uc.uid;
            }
        if (sender <= 0)
            continue;                         /* no credentials: cannot attribute it */

        buf[len] = '\0';
        service_manager_notify(sender, sender_uid, buf);
    }
    return 0;
}

int notify_start(void) {
    if (notify_fd >= 0)
        return 0;
    if (!event)
        return -1;

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        perror("[notify] socket");
        return -1;
    }

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int nlen = snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "coreinitd-notify-%d", (int)getpid());
    int on = 1;
    if (nlen < 0 || (size_t)nlen >= sizeof(addr.sun_path) - 1 ||
        bind(fd, (struct sockaddr *)&addr, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) < 0) {
        perror("[notify] bind/setsockopt");
        close(fd);
        return -1;
    }

    if (sd_event_add_io(event, &notify_source, fd, EPOLLIN, on_notify, NULL) < 0) {
        fprintf(stderr, "[notify] cannot watch the notification socket\n");
        close(fd);
        return -1;
    }

    notify_fd = fd;
    snprintf(notify_path, sizeof(notify_path), "@coreinitd-notify-%d", (int)getpid());
    service_manager_set_notify_path(notify_path);
    return 0;
}

void notify_stop(void) {
    service_manager_set_notify_path(NULL);
    if (notify_source) {
        sd_event_source_unref(notify_source);
        notify_source = NULL;
    }
    if (notify_fd >= 0) {
        close(notify_fd);
        notify_fd = -1;
    }
}
