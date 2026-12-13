#ifndef COREINITD_NOTIFY_H
#define COREINITD_NOTIFY_H

/*
 * sd_notify(3) receiver for Type=notify services. One datagram socket (abstract namespace,
 * SO_PASSCRED) serves every service; the sender is identified by the kernel-verified PID in
 * SCM_CREDENTIALS and handed to the service manager together with the message text.
 * Services find the socket through $NOTIFY_SOCKET (set by the service manager).
 */

/* Create the socket and watch it on the event loop; sets the path in service_manager.
 * Returns 0, or -1 (Type=notify then falls back to Type=simple with a warning). */
int notify_start(void);
void notify_stop(void);

#endif
