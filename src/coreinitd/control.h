#ifndef COREINITD_CONTROL_H
#define COREINITD_CONTROL_H

#include <stddef.h>
#include <systemd/sd-event.h>
#include "unit_loader.h"

/*
 * Control channel: lets `coreinitd start|stop|restart|status|...` talk to the
 * running daemon, because the process table, sockets and manager environment
 * only exist inside that process.
 *
 * Transport: a UNIX stream socket, mode 0600, only the same user (or root)
 * may connect. One request per connection:
 *     request:  one line, words separated by spaces ("double" quotes allowed)
 *     response: first line = exit code, remaining lines = text for the user
 *
 * Socket location, first match wins:
 *     --control-socket PATH, or $COREINITD_SOCKET
 *     $XDG_RUNTIME_DIR/coreinitd/control.sock        (per-user manager)
 *     /run/coreinitd/control.sock                    (root)
 *     /tmp/coreinitd-UID/control.sock                (fallback)
 */

#define CONTROL_STATUS_NOT_ACTIVE 3   /* `status`: unit exists but is not active */
#define CONTROL_STATUS_NO_SUCH_UNIT 4 /* `status`: unknown unit (systemctl uses the same codes) */
#define CONTROL_EXIT_NO_DAEMON 3      /* client: nothing is listening on the socket */

/* Commands the client understands; the CLI treats these words as a command. */
int control_is_command(const char *word);

/* Resolve the socket path into `out`. `override` may be NULL. 0 on success. */
int control_socket_path(const char *override, char *out, size_t out_len);

/*
 * Daemon side. control_start() begins listening on the event loop; it returns
 * -1 (and the daemon carries on without control) if the socket cannot be
 * created or another live daemon already owns it. `units` must stay valid.
 */
int control_start(sd_event *event, Unit *units, size_t unit_count, const char *override);
void control_stop(void);

/*
 * Execute one request line and write the user-facing text to `out`.
 * Returns the command's exit code (0 = success). Exposed for tests.
 */
int control_handle_request(const char *line, char *out, size_t out_len);

/* `daemon-reload`: the daemon registers a function that re-reads the unit files, writes a summary
 * into msg and returns the exit code. */
void control_set_reload_handler(int (*fn)(char *msg, size_t len));

/* Client side: send argv as one request, print the reply. Returns the exit code to use. */
int control_client(const char *override, int argc, char **argv);

#endif
