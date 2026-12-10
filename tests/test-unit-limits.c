#include "unit_loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); failures++; } } while (0)

static char path[] = "/tmp/coreinitd-limits.XXXXXX";

static void put_n(FILE *f, char c, size_t n) { while (n--) fputc(c, f); }

/* Write a unit file with `body` (fixture(f) fills it) and load it. */
static int load(void (*fixture)(FILE *), Unit *u) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror("fopen"); exit(77); }
    fixture(f);
    fclose(f);
    memset(u, 0, sizeof(*u));
    return load_unit(path, u);
}

static void fx_basic(FILE *f) {
    fputs("[Service]\nExecStart=/bin/echo ", f);
    put_n(f, 'x', 700);
    fputs("\nEnvironment=A=1 \\\n  B=2 \\\n  C=3\n# comment\nRestart=always\nBogus=", f);
    put_n(f, 'y', 5000);
    fputs("\nRestartSec=3\n", f);
}

/* A line of exactly UNIT_LINE_MAX-1 bytes is accepted (and truncated by the field), one byte more is dropped. */
static void fx_edge(FILE *f) {
    size_t key = strlen("Description=");
    fputs("[Unit]\nDescription=", f);
    put_n(f, 'a', UNIT_LINE_MAX - 1 - key);
    fputs("\n[Service]\nRestartSec=1\nRestart=no\nType=", f);
    put_n(f, 'b', UNIT_LINE_MAX - strlen("Type="));   /* the line is one byte too long */
    fputs("\nKillMode=process\n", f);
}

static void fx_misc(FILE *f) {
    fputs("[Service]\r\nRestart=always\r\n", f);          /* CRLF */
    fputs("Description=with\0nul\n", f);                  /* NUL: whole line dropped */
    fwrite("Slice=a\0b\n", 1, 10, f);
    fputs("KillMode=process\n", f);
    fputs("ExecStart=/bin/true \\\n", f);                  /* continuation overflows: dropped with its tail */
    put_n(f, 'z', 3000);
    fputs(" \\\n", f);
    put_n(f, 'z', 3000);
    fputs("\nRestartSec=7\n", f);
    fputs("TimeoutStopSec=9 \\", f);                        /* dangling backslash, no newline at EOF */
}

static void fx_empty(FILE *f) { (void)f; }

int main(void) {
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 77; }
    close(fd);

    Unit u;

    CHECK(load(fx_basic, &u) == 0, "basic load");
    CHECK(strlen(u.exec_start) == strlen("/bin/echo ") + 700, "long ExecStart kept whole (%zu)", strlen(u.exec_start));
    CHECK(u.environment.count == 1 && strcmp(u.environment.values[0], "A=1 B=2 C=3") == 0,
          "continuation joined: '%s' (count %zu)", u.environment.values[0], u.environment.count);
    CHECK(strcmp(u.restart, "always") == 0, "line after continuation parsed");
    CHECK(strcmp(u.restart_sec, "3") == 0, "parsing resumes after an overlong line (%s)", u.restart_sec);

    CHECK(load(fx_edge, &u) == 0, "edge load");
    CHECK(strlen(u.description) == sizeof(u.description) - 1, "max-length line is kept (truncated to the field)");
    CHECK(strcmp(u.restart_sec, "1") == 0, "key after max-length line parsed");
    CHECK(strcmp(u.restart, "no") == 0, "key before overlong line parsed");
    CHECK(u.type_name[0] == '\0', "overlong line is dropped, not stored");
    CHECK(strcmp(u.kill_mode, "process") == 0, "key after overlong line parsed");

    CHECK(load(fx_misc, &u) == 0, "misc load");
    CHECK(strcmp(u.restart, "always") == 0, "CRLF line parsed (%s)", u.restart);
    CHECK(u.description[0] == '\0', "NUL line dropped");
    CHECK(u.slice[0] == '\0', "NUL line dropped (slice)");
    CHECK(strcmp(u.kill_mode, "process") == 0, "key after NUL lines parsed");
    CHECK(u.exec_start[0] == '\0', "overflowing continuation dropped");
    CHECK(strcmp(u.restart_sec, "7") == 0, "continued lines of a dropped line are not parsed as keys (%s)", u.restart_sec);
    CHECK(strcmp(u.timeout_stop_sec, "9") == 0, "dangling backslash at EOF without newline (%s)", u.timeout_stop_sec);

    CHECK(load(fx_empty, &u) == 0, "empty file loads");
    CHECK(load_unit("/nonexistent/dir/x.service", &u) != 0, "missing file fails");
    CHECK(load_unit(NULL, &u) != 0 && load_unit(path, NULL) != 0, "NULL arguments rejected");

    unlink(path);
    if (failures) return 1;
    printf("unit limit tests passed\n");
    return 0;
}
