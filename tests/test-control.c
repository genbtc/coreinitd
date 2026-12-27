#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "control.h"

/* The control module is linked without the socket and event-loop modules, so provide the one
 * symbol it needs from socket_activation.c (nothing is ever listening in this test). */
int socket_activation_is_listening(const Unit *unit) {
    (void)unit;
    return 0;
}

const char *socket_activation_first_address(const Unit *unit) {
    (void)unit;
    return NULL;
}

int socket_activation_start_unit(Unit *unit) { (void)unit; return 0; }
int socket_activation_stop_unit(Unit *unit) { (void)unit; return 0; }
int timerd_start_unit(Unit *unit) { (void)unit; return 0; }
int timerd_stop_unit(Unit *unit) { (void)unit; return 0; }
int timerd_is_active(const Unit *unit) { (void)unit; return 0; }

/* service_manager.c expects the daemon's global event loop pointer. */
sd_event *event = NULL;

static int failures = 0;

static void expect_int(const char *label, int got, int want) {
    if (got != want) {
        fprintf(stderr, "%s: got %d, want %d\n", label, got, want);
        failures++;
    }
}

static void expect_contains(const char *label, const char *got, const char *needle) {
    if (!strstr(got, needle)) {
        /* Print only the start: some outputs (show-environment) are large. */
        fprintf(stderr, "%s: output starting '%.60s' does not contain '%s'\n", label, got, needle);
        failures++;
    }
}

int main(void) {
    char out[4096];

    /* Command words the CLI hands over to the daemon. */
    expect_int("is_command start", control_is_command("start"), 1);
    expect_int("is_command show-environment", control_is_command("show-environment"), 1);
    expect_int("is_command option", control_is_command("--check"), 0);
    expect_int("is_command null", control_is_command(NULL), 0);

    /* Request handling without any loaded units. */
    expect_int("empty", control_handle_request("", out, sizeof(out)), 1);
    expect_int("blank", control_handle_request("   ", out, sizeof(out)), 1);
    expect_int("unknown verb", control_handle_request("frobnicate x", out, sizeof(out)), 1);
    expect_contains("unknown verb msg", out, "unknown command");
    expect_int("unterminated quote", control_handle_request("start \"x", out, sizeof(out)), 1);
    expect_contains("unterminated quote msg", out, "malformed");

    expect_int("start missing arg", control_handle_request("start", out, sizeof(out)), 1);
    expect_contains("start missing arg msg", out, "missing unit name");
    expect_int("stop unknown unit", control_handle_request("stop nosuch", out, sizeof(out)),
               CONTROL_STATUS_NO_SUCH_UNIT);
    expect_int("status unknown unit", control_handle_request("status nosuch.service", out, sizeof(out)),
               CONTROL_STATUS_NO_SUCH_UNIT);
    expect_int("status table", control_handle_request("status", out, sizeof(out)), 0);
    expect_contains("status table header", out, "TYPE\tNAME\tSTATE");

    /* Manager environment through the control channel, including quoting. */
    unsetenv("CT_A");
    unsetenv("CT_B");
    expect_int("set-environment", control_handle_request("set-environment CT_A=1 \"CT_B=two words\"", out, sizeof(out)), 0);
    expect_int("set value A", getenv("CT_A") && strcmp(getenv("CT_A"), "1") == 0, 1);
    expect_int("set value B", getenv("CT_B") && strcmp(getenv("CT_B"), "two words") == 0, 1);
    expect_int("set-environment bad", control_handle_request("set-environment 1bad=x", out, sizeof(out)), 1);
    expect_int("set-environment no args", control_handle_request("set-environment", out, sizeof(out)), 1);

    /* The whole environment has to fit, or the variables appended last would be missing. */
    size_t big_len = 512 * 1024;
    char *big = malloc(big_len);
    if (!big) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }
    expect_int("show-environment", control_handle_request("show-environment", big, big_len), 0);
    expect_contains("show has A", big, "CT_A=1\n");
    expect_contains("show has B", big, "CT_B=two words\n");
    free(big);

    expect_int("unset-environment", control_handle_request("unset-environment CT_A CT_B", out, sizeof(out)), 0);
    expect_int("unset A", getenv("CT_A") == NULL, 1);
    expect_int("unset B", getenv("CT_B") == NULL, 1);
    expect_int("unset bad", control_handle_request("unset-environment bad-name", out, sizeof(out)), 1);

    /* A reply that does not fit must say so instead of silently ending mid-output. */
    char small[64];
    expect_int("truncated rc", control_handle_request("show-environment", small, sizeof(small)), 0);
    expect_contains("truncation marker", small, "[output truncated]");
    expect_int("truncated stays inside buffer", strlen(small) < sizeof(small), 1);

    /* Even a one-byte-too-small buffer (reply fills it exactly) must be marked. */
    char tiny[8];
    expect_int("tiny rc", control_handle_request("status", tiny, sizeof(tiny)), 0);
    expect_contains("tiny marker", tiny, "[...]");
    expect_int("tiny stays terminated", strlen(tiny) < sizeof(tiny), 1);

    /* A buffer too small even for the short marker is dotted out, never overrun. */
    char minuscule[3];
    expect_int("minuscule rc", control_handle_request("status", minuscule, sizeof(minuscule)), 0);
    expect_int("minuscule terminated", strlen(minuscule) < sizeof(minuscule), 1);

    /* Socket path resolution: override wins, then $COREINITD_SOCKET, then XDG. */
    char path[256];
    setenv("COREINITD_SOCKET", "/tmp/from-env.sock", 1);
    setenv("XDG_RUNTIME_DIR", "/run/user/4242", 1);
    expect_int("path override rc", control_socket_path("/tmp/override.sock", path, sizeof(path)), 0);
    expect_contains("path override", path, "/tmp/override.sock");
    expect_int("path env rc", control_socket_path(NULL, path, sizeof(path)), 0);
    expect_contains("path env", path, "/tmp/from-env.sock");
    unsetenv("COREINITD_SOCKET");
    expect_int("path xdg rc", control_socket_path(NULL, path, sizeof(path)), 0);
    expect_contains("path xdg", path, "/run/user/4242/coreinitd/control.sock");

    char longpath[300];
    memset(longpath, 'a', sizeof(longpath) - 1);
    longpath[0] = '/';
    longpath[sizeof(longpath) - 1] = '\0';
    expect_int("path too long rejected", control_socket_path(longpath, path, sizeof(path)), -1);

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }

    puts("control tests passed");
    return 0;
}
