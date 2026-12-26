#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <systemd/sd-event.h>
#include "exec_hooks.h"

/* logging.c expects the daemon's event loop pointer */
sd_event *event = NULL;

static int failures = 0;

static void expect_int(const char *label, int got, int want) {
    if (got != want) {
        fprintf(stderr, "%s: got %d, want %d\n", label, got, want);
        failures++;
    }
}

static void expect_str(const char *label, const char *got, const char *want) {
    if (!got || strcmp(got, want) != 0) {
        fprintf(stderr, "%s: got '%s', want '%s'\n", label, got ? got : "(null)", want);
        failures++;
    }
}

static void expect_unset(const char *label, const char *name) {
    if (getenv(name)) {
        fprintf(stderr, "%s: %s should be unset, is '%s'\n", label, name, getenv(name));
        failures++;
    }
}

static void add_post(Unit *u, const char *value) {
    snprintf(u->exec_start_post.values[u->exec_start_post.count++], UNIT_VALUE_LEN, "%s", value);
}

/* Split `line` and offer it to the builtin handler; returns handled (1/0) and sets *status. */
static int builtin(const char *line, int *status) {
    char storage[512];
    char *argv[16];
    int argc = exec_split_words(line, storage, sizeof(storage), argv, 16);
    *status = -1;
    if (argc <= 0)
        return 0;
    return exec_try_builtin(argv, argc, status);
}

int main(void) {
    char storage[64];
    char *argv[8];

    /* Word splitting */
    expect_int("split plain", exec_split_words("a b  c", storage, sizeof(storage), argv, 8), 3);
    expect_str("split w1", argv[1], "b");

    expect_int("split dq", exec_split_words("x \"a b\" y", storage, sizeof(storage), argv, 8), 3);
    expect_str("split dq word", argv[1], "a b");

    expect_int("split sq", exec_split_words("x 'a \"b\"'", storage, sizeof(storage), argv, 8), 2);
    expect_str("split sq word", argv[1], "a \"b\"");

    expect_int("split empty word", exec_split_words("x \"\" y", storage, sizeof(storage), argv, 8), 3);
    expect_str("split empty", argv[1], "");

    expect_int("split open quote", exec_split_words("x \"oops", storage, sizeof(storage), argv, 8), -1);
    expect_int("split too many", exec_split_words("1 2 3", storage, sizeof(storage), argv, 2), -1);
    expect_int("split overflow", exec_split_words("aaaaaaaaaa", storage, 4, argv, 8), -1);
    expect_int("split blank", exec_split_words("   ", storage, sizeof(storage), argv, 8), 0);

    /* Manager environment */
    unsetenv("XT_A");
    expect_int("set rc", manager_env_set("XT_A=hello world"), 0);
    expect_str("set value", getenv("XT_A"), "hello world");
    expect_int("set empty value", manager_env_set("XT_E="), 0);
    expect_str("set empty", getenv("XT_E"), "");
    expect_int("set bad name", manager_env_set("1X=y"), -1);
    expect_int("set no equals", manager_env_set("nope"), -1);
    expect_int("unset rc", manager_env_unset("XT_A"), 0);
    expect_unset("unset", "XT_A");
    expect_int("unset bad", manager_env_unset("bad-name"), -1);

    /* Builtin: systemctl --user set-environment (the real gpg-agent-ssh.socket line) */
    int st;
    unsetenv("SSH_AUTH_SOCK");
    expect_int("builtin set handled",
               builtin("/bin/systemctl --user set-environment SSH_AUTH_SOCK=/run/user/1/gnupg/S.gpg-agent.ssh", &st), 1);
    expect_int("builtin set status", st, 0);
    expect_str("builtin set value", getenv("SSH_AUTH_SOCK"), "/run/user/1/gnupg/S.gpg-agent.ssh");

    expect_int("builtin multi handled", builtin("systemctl set-environment XT_B=1 \"XT_C=two words\"", &st), 1);
    expect_str("multi b", getenv("XT_B"), "1");
    expect_str("multi c", getenv("XT_C"), "two words");

    expect_int("builtin unset handled", builtin("systemctl --user unset-environment XT_B XT_C", &st), 1);
    expect_int("builtin unset status", st, 0);
    expect_unset("unset b", "XT_B");
    expect_unset("unset c", "XT_C");

    expect_int("builtin bad assignment handled", builtin("systemctl --user set-environment bad", &st), 1);
    expect_int("builtin bad assignment status", st, 1);

    expect_int("builtin set with no args handled", builtin("systemctl --user set-environment", &st), 1);
    expect_int("builtin set with no args status", st, 1);

    setenv("XT_IMPORT", "x", 1);
    expect_int("import present handled", builtin("systemctl --user import-environment XT_IMPORT", &st), 1);
    expect_int("import present status", st, 0);
    unsetenv("XT_IMPORT");
    expect_int("import missing handled", builtin("systemctl --user import-environment XT_IMPORT", &st), 1);
    expect_int("import missing status", st, 1);

    /* Not builtins: other verbs and other programs run normally */
    expect_int("other verb not builtin", builtin("systemctl --user start foo.service", &st), 0);
    expect_int("other program not builtin", builtin("/usr/bin/dunstctl reload", &st), 0);
    expect_int("flags only not builtin", builtin("systemctl --user", &st), 0);

    /* ExecStartPost= end to end, from the manager process */
    Unit u;
    memset(&u, 0, sizeof(u));
    snprintf(u.name, sizeof(u.name), "%s", "/etc/units/gpg-agent-ssh.socket");
    setenv("XDG_RUNTIME_DIR", "/run/user/4242", 1);
    unsetenv("SSH_AUTH_SOCK");

    add_post(&u, "-/bin/systemctl --user set-environment SSH_AUTH_SOCK=%t/gnupg/S.gpg-agent.ssh");
    add_post(&u, "-/bin/false");
    add_post(&u, "/bin/sh -c 'exit 3'");
    add_post(&u, "/bin/true");

    /* One failure: `exit 3` (no '-'); `-/bin/false` is ignored, builtin and /bin/true succeed. */
    expect_int("post failures", exec_run_start_post(&u), 1);
    expect_str("post set-environment applied in manager", getenv("SSH_AUTH_SOCK"),
               "/run/user/4242/gnupg/S.gpg-agent.ssh");

    /* A child started afterwards inherits it. */
    FILE *p = popen("printf %s \"$SSH_AUTH_SOCK\"", "r");
    char buf[128] = "";
    if (p) {
        if (!fgets(buf, sizeof(buf), p))
            buf[0] = '\0';
        pclose(p);
    }
    expect_str("later child inherits", buf, "/run/user/4242/gnupg/S.gpg-agent.ssh");

    expect_int("post null unit", exec_run_start_post(NULL), 0);

    /* --- exec_command_is_direct --- */
    expect_int("direct plain", exec_command_is_direct("/usr/bin/dunst -verbosity warn"), 1);
    expect_int("direct quotes", exec_command_is_direct("/bin/sh -c 'trap \"x\" HUP; while :; do sleep 1; done'"), 1);
    expect_int("direct dq plain", exec_command_is_direct("/bin/echo \"two words\""), 1);
    expect_int("shell var", exec_command_is_direct("/bin/echo $HOME"), 0);
    expect_int("shell var in dq", exec_command_is_direct("/bin/echo \"$HOME\""), 0);
    expect_int("shell semicolon", exec_command_is_direct("/bin/true; /bin/false"), 0);
    expect_int("shell redirect", exec_command_is_direct("/bin/true > /dev/null"), 0);
    expect_int("shell pipe", exec_command_is_direct("/bin/true | cat"), 0);
    expect_int("shell glob", exec_command_is_direct("/bin/ls *.c"), 0);
    expect_int("shell assignment", exec_command_is_direct("FOO=1 /bin/true"), 0);
    expect_int("shell backslash", exec_command_is_direct("/bin/echo a\\ b"), 0);
    expect_int("unterminated quote", exec_command_is_direct("/bin/echo 'oops"), 0);
    expect_int("direct null", exec_command_is_direct(NULL), 0);

    /* --- exec_parse_prefix --- */
    {
        ExecPrefix px;
        const char *rest = exec_parse_prefix("  -@+ /bin/true  x", &px);
        expect_str("prefix rest", rest, "/bin/true  x");
        expect_int("prefix ignore_failure", px.ignore_failure, 1);
        expect_int("prefix flags", (int)px.flags, (int)(EXEC_FLAG_ARGV0 | EXEC_FLAG_PRIVILEGED));
        rest = exec_parse_prefix("/bin/true", &px);
        expect_str("no prefix rest", rest, "/bin/true");
        expect_int("no prefix ignore", px.ignore_failure, 0);
        expect_int("no prefix flags", (int)px.flags, 0);
        rest = exec_parse_prefix(":!/bin/true", &px);
        expect_int("colon/bang flags", (int)px.flags, (int)(EXEC_FLAG_NO_EXPAND | EXEC_FLAG_PRIVILEGED));
        rest = exec_parse_prefix("-", &px);
        expect_str("prefix only", rest, "");
    }

    /* --- exec_run_list: order, stop_on_failure, context env, timeout --- */
    {
        char tmpl[] = "/tmp/coreinitd-execlist.XXXXXX";
        int fd = mkstemp(tmpl);
        if (fd < 0) { perror("mkstemp"); return 77; }
        close(fd);

        Unit lu;
        memset(&lu, 0, sizeof(lu));
        snprintf(lu.name, sizeof(lu.name), "%s", "/etc/units/list.service");
        UnitStringList list;
        memset(&list, 0, sizeof(list));
        char cmd[512];

        snprintf(cmd, sizeof(cmd), "/bin/sh -c 'echo one >> %s'", tmpl);
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", cmd);
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", "/bin/sh -c 'exit 4'");
        snprintf(cmd, sizeof(cmd), "/bin/sh -c 'echo three >> %s'", tmpl);
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", cmd);

        expect_int("list continues past failure", exec_run_list(&lu, &list, "ExecTest", 5, 0, NULL), 1);
        expect_int("list stops at failure", exec_run_list(&lu, &list, "ExecTest", 5, 1, NULL), 1);

        FILE *f = fopen(tmpl, "r");
        char got[256] = "";
        size_t n = f ? fread(got, 1, sizeof(got) - 1, f) : 0;
        got[n] = '\0';
        if (f) fclose(f);
        /* run 1: one, three; run 2 (stop_on_failure): one only */
        expect_str("list output order", got, "one\nthree\none\n");

        /* $MAINPID and the stop-post variables reach the command */
        memset(&list, 0, sizeof(list));
        snprintf(cmd, sizeof(cmd), "/bin/sh -c 'printf \"%%s %%s %%s %%s\" \"$MAINPID\" \"$SERVICE_RESULT\" \"$EXIT_CODE\" \"$EXIT_STATUS\" > %s'", tmpl);
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", cmd);
        ExecContext ctx = { .main_pid = 4321, .service_result = "exit-code", .exit_code = "exited", .exit_status = "7" };
        expect_int("ctx run", exec_run_list(&lu, &list, "ExecTest", 5, 0, &ctx), 0);
        f = fopen(tmpl, "r");
        n = f ? fread(got, 1, sizeof(got) - 1, f) : 0;
        got[n] = '\0';
        if (f) fclose(f);
        expect_str("ctx env", got, "4321 exit-code exited 7");

        /* A command over its timeout fails, and its whole process group is killed. */
        memset(&list, 0, sizeof(list));
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", "/bin/sh -c 'sleep 30 & wait'");
        time_t t0 = time(NULL);
        expect_int("timeout fails", exec_run_list(&lu, &list, "ExecTest", 1, 0, NULL), 1);
        if (time(NULL) - t0 > 4) { fprintf(stderr, "timeout took too long\n"); failures++; }

        /* '-' hides a timeout/failure; empty and NULL inputs are no-ops */
        memset(&list, 0, sizeof(list));
        snprintf(list.values[list.count++], UNIT_VALUE_LEN, "%s", "-/bin/false");
        expect_int("ignored failure", exec_run_list(&lu, &list, "ExecTest", 5, 1, NULL), 0);
        expect_int("null list", exec_run_list(&lu, NULL, "ExecTest", 5, 0, NULL), 0);
        expect_int("null unit", exec_run_list(NULL, &list, "ExecTest", 5, 0, NULL), 0);

        unlink(tmpl);
    }

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }

    puts("exec_hooks tests passed");
    return 0;
}
