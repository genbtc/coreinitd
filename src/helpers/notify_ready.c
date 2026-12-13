// notify_ready.c
// Sends a sd_notify(3) message to the service manager: "READY=1" by default, or the
// arguments joined by newlines (e.g. notify_ready READY=1 STATUS=up MAINPID=123).

#include <systemd/sd-daemon.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    char msg[2048] = "";
    if (argc < 2) {
        snprintf(msg, sizeof(msg), "READY=1");
    } else {
        for (int i = 1; i < argc; i++) {
            if (strlen(msg) + strlen(argv[i]) + 2 > sizeof(msg)) {
                fprintf(stderr, "message too long\n");
                return 1;
            }
            strcat(msg, argv[i]);
            strcat(msg, "\n");
        }
    }
    int r = sd_notify(0, msg);
    if (r < 0) {
        perror("sd_notify failed");
        return 1;
    } else if (r == 0) {
        fprintf(stderr, "No notification socket\n");
        return 2;
    }
    return 0;
}
