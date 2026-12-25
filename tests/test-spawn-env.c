#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-event.h>
#include "spawn_env.h"

/* logging.c expects the daemon's event loop pointer */
sd_event *event = NULL;

static int failures = 0;

static void expect_str(const char *label, const char *got, const char *want) {
    if (!got || strcmp(got, want) != 0) {
        fprintf(stderr, "%s: got '%s', want '%s'\n", label, got ? got : "(null)", want);
        failures++;
    }
}

static void expect_int(const char *label, int got, int want) {
    if (got != want) {
        fprintf(stderr, "%s: got %d, want %d\n", label, got, want);
        failures++;
    }
}

static void add_env(Unit *u, const char *value) {
    snprintf(u->environment.values[u->environment.count++], UNIT_VALUE_LEN, "%s", value);
}

int main(void) {
    char out[128];

    setenv("HOME", "/home/tester", 1);
    setenv("XDG_RUNTIME_DIR", "/run/user/4242", 1);

    /* Specifiers */
    expect_int("%h rc", expand_specifiers("%h/.cache", out, sizeof(out), "x.service"), 0);
    expect_str("%h", out, "/home/tester/.cache");

    expect_int("%t rc", expand_specifiers("%t/gnupg/S.gpg-agent", out, sizeof(out), "x.service"), 0);
    expect_str("%t", out, "/run/user/4242/gnupg/S.gpg-agent");

    expect_int("%n rc", expand_specifiers("%n", out, sizeof(out), "/etc/units/dunst.service"), 0);
    expect_str("%n uses basename", out, "dunst.service");

    expect_int("%p rc", expand_specifiers("%p", out, sizeof(out), "/etc/units/dunst.service"), 0);
    expect_str("%p strips suffix", out, "dunst");

    expect_int("%% rc", expand_specifiers("100%%", out, sizeof(out), "x.service"), 0);
    expect_str("%%", out, "100%");

    expect_int("unknown rc", expand_specifiers("a%zb", out, sizeof(out), "x.service"), 0);
    expect_str("unknown specifier kept", out, "a%zb");

    expect_int("trailing % rc", expand_specifiers("50%", out, sizeof(out), "x.service"), 0);
    expect_str("trailing %", out, "50%");

    expect_int("no specifiers rc", expand_specifiers("/usr/bin/dunst --flag", out, sizeof(out), "x.service"), 0);
    expect_str("plain text unchanged", out, "/usr/bin/dunst --flag");

    char tiny[8];
    expect_int("overflow rejected", expand_specifiers("%h/.cache", tiny, sizeof(tiny), "x.service"), -1);
    expect_int("null input rejected", expand_specifiers(NULL, out, sizeof(out), "x.service"), -1);

    /* Environment= */
    Unit u;
    memset(&u, 0, sizeof(u));
    snprintf(u.name, sizeof(u.name), "%s", "envtest.service");

    unsetenv("T_PLAIN");
    unsetenv("T_QUOTED");
    unsetenv("T_MULTI_A");
    unsetenv("T_MULTI_B");
    unsetenv("T_SPEC");
    unsetenv("T_BAD");

    add_env(&u, "T_PLAIN=bar");
    add_env(&u, "\"T_QUOTED=has space\"");
    add_env(&u, "T_MULTI_A=1 T_MULTI_B=2");
    add_env(&u, "T_SPEC=%h/x");

    expect_int("apply rc", apply_unit_environment(&u), 0);
    expect_str("plain", getenv("T_PLAIN"), "bar");
    expect_str("quoted with space", getenv("T_QUOTED"), "has space");
    expect_str("multi a", getenv("T_MULTI_A"), "1");
    expect_str("multi b", getenv("T_MULTI_B"), "2");
    expect_str("specifier in value", getenv("T_SPEC"), "/home/tester/x");

    /* Empty value is legal (syncthing uses STLOGFORMATTIMESTAMP=) */
    Unit e;
    memset(&e, 0, sizeof(e));
    add_env(&e, "\"T_EMPTY=\"");
    expect_int("empty rc", apply_unit_environment(&e), 0);
    expect_str("empty value set", getenv("T_EMPTY"), "");

    /* Bad entries are skipped but do not block the good ones */
    Unit b;
    memset(&b, 0, sizeof(b));
    add_env(&b, "1BAD=x");
    add_env(&b, "noequals");
    add_env(&b, "\"T_OPEN=unterminated");
    add_env(&b, "T_BAD=ok");
    expect_int("bad entries rc", apply_unit_environment(&b), -1);
    expect_str("good entry still applied", getenv("T_BAD"), "ok");

    expect_int("null unit rejected", apply_unit_environment(NULL), -1);

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }

    puts("spawn_env tests passed");
    return 0;
}
