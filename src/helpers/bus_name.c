// bus_name.c — test helper: wait DELAY seconds, then own a D-Bus name and sit on the bus.
// usage: bus_name NAME [DELAY]  (system bus as root, user bus otherwise; DBUS_*_BUS_ADDRESS is honoured)
#include <systemd/sd-bus.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s NAME [DELAY]\n", argv[0]);
        return 2;
    }
    if (argc > 2)
        usleep((useconds_t)(atof(argv[2]) * 1e6));
    sd_bus *bus = NULL;
    int r = geteuid() == 0 ? sd_bus_open_system(&bus) : sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "cannot connect to the bus: %d\n", r);
        return 1;
    }
    r = sd_bus_request_name(bus, argv[1], 0);
    if (r < 0) {
        fprintf(stderr, "cannot own %s: %d\n", argv[1], r);
        return 1;
    }
    for (;;) {
        r = sd_bus_process(bus, NULL);
        if (r < 0)
            return 1;
        if (r == 0)
            sd_bus_wait(bus, (uint64_t)-1);
    }
}
