// logging.c — a small logging backend for service output
//
// StandardOutput=/StandardError= set to journal, syslog (or either with +console) point the service at
// a pipe that coreinitd reads from its event loop. Each complete line is
//   - written to <log dir>/<SyslogIdentifier>.log with a timestamp (journal), or
//   - sent to the syslog socket (/dev/log, or $COREINITD_SYSLOG_SOCKET) as an RFC 3164 datagram (syslog),
// and with +console also copied to coreinitd's own stderr.
// There is no systemd-journald here: "journal" means coreinitd's own per-service log files.
// A "<N>" prefix on a line sets its priority (SyslogLevelPrefix=), LogLevelMax= drops chattier lines.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-event.h>
#include "logging.h"
#include "event_loop.h"
#include "spawn_env.h"

#define LINE_MAX_BYTES 8192

typedef struct Capture {
    char unit_name[128];
    char ident[64];
    int rfd, wfd;
    int to_syslog, to_console;
    int level, facility, level_max;
    int level_prefix;
    sd_event_source *source, *flush_timer;
    char buf[LINE_MAX_BYTES];
    size_t len;
    int file_fd;
    int syslog_fd;
    struct Capture *next;
} Capture;

static Capture *captures = NULL;

int logging_spec_is_capture(const char *spec) {
    return strcasecmp(spec, "journal") == 0 || strcasecmp(spec, "journal+console") == 0 ||
           strcasecmp(spec, "syslog") == 0 || strcasecmp(spec, "syslog+console") == 0;
}

int logging_unit_captures(const Unit *unit) {
    return unit && unit->type == UNIT_SERVICE &&
           (logging_spec_is_capture(unit->standard_output) || logging_spec_is_capture(unit->standard_error));
}

static const char *const level_names[8] = { "emerg", "alert", "crit", "err", "warning", "notice", "info", "debug" };

int logging_parse_level(const char *text) {
    if (!text || !*text)
        return -1;
    if (text[0] >= '0' && text[0] <= '7' && !text[1])
        return text[0] - '0';
    for (int i = 0; i < 8; i++)
        if (strcasecmp(text, level_names[i]) == 0)
            return i;
    if (strcasecmp(text, "warn") == 0) return 4;
    if (strcasecmp(text, "error") == 0) return 3;
    return -1;
}

int logging_parse_facility(const char *text) {
    static const char *const names[] = { "kern", "user", "mail", "daemon", "auth", "syslog", "lpr", "news",
                                         "uucp", "cron", "authpriv", "ftp" };
    for (int i = 0; i < 12; i++)
        if (strcasecmp(text, names[i]) == 0)
            return i;
    if (strncasecmp(text, "local", 5) == 0 && text[5] >= '0' && text[5] <= '7' && !text[6])
        return 16 + (text[5] - '0');
    return -1;
}

static Capture *find_capture(const char *name) {
    for (Capture *c = captures; c; c = c->next)
        if (strcmp(c->unit_name, name) == 0)
            return c;
    return NULL;
}

static int open_log_file(Capture *c) {
    if (c->file_fd >= 0)
        return c->file_fd;
    char base[512], dir[600], path[700];
    if (exec_directory_base(3, base, sizeof(base)) < 0)
        return -1;
    snprintf(dir, sizeof(dir), "%s/coreinitd", base);
    for (char *p = dir + 1; ; p++) {
        if (*p == '/' || *p == '\0') {
            char saved = *p;
            *p = '\0';
            mkdir(dir, 0755);
            *p = saved;
            if (!saved)
                break;
        }
    }
    snprintf(path, sizeof(path), "%s/%s.log", dir, c->ident);
    c->file_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (c->file_fd < 0)
        fprintf(stderr, "[logging] cannot open %s: %s\n", path, strerror(errno));
    return c->file_fd;
}

static void send_syslog(Capture *c, int level, const char *msg) {
    if (c->syslog_fd < 0) {
        const char *path = getenv("COREINITD_SYSLOG_SOCKET");
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", path && *path ? path : "/dev/log");
        int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0)
            return;
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
            close(fd);
            return;                                 /* no syslog daemon: try again with the next line */
        }
        c->syslog_fd = fd;
    }
    char ts[32], out[LINE_MAX_BYTES + 160];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%b %e %H:%M:%S", &tm);
    int n = snprintf(out, sizeof(out), "<%d>%s %s: %s", c->facility * 8 + level, ts, c->ident, msg);
    if (n > 0 && send(c->syslog_fd, out, (size_t)n, MSG_NOSIGNAL) < 0 && errno != EAGAIN) {
        close(c->syslog_fd);
        c->syslog_fd = -1;
    }
}

static void emit_line(Capture *c, char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n'))
        len--;
    line[len] = '\0';
    if (len == 0)
        return;

    int level = c->level;
    if (c->level_prefix && len >= 3 && line[0] == '<' && line[1] >= '0' && line[1] <= '7' && line[2] == '>') {
        level = line[1] - '0';
        line += 3;
        len -= 3;
    }
    if (level > c->level_max)
        return;

    if (c->to_syslog)
        send_syslog(c, level, line);
    else {
        int fd = open_log_file(c);
        if (fd >= 0) {
            char ts[40], out[LINE_MAX_BYTES + 120];
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S%z", &tm);
            int n = snprintf(out, sizeof(out), "%s %s: %s\n", ts, c->ident, line);
            if (n > 0 && write(fd, out, (size_t)n) < 0)
                fprintf(stderr, "[logging] write failed for %s: %s\n", c->ident, strerror(errno));
        }
    }
    if (c->to_console)
        fprintf(stderr, "%s: %s\n", c->ident, line);
}

static void process_buffer(Capture *c, int flush_partial) {
    size_t start = 0;
    for (size_t i = 0; i < c->len; i++) {
        if (c->buf[i] == '\n') {
            emit_line(c, c->buf + start, i - start);
            start = i + 1;
        }
    }
    if (start < c->len) {
        if (flush_partial || c->len - start >= LINE_MAX_BYTES - 1) {
            emit_line(c, c->buf + start, c->len - start);
            start = c->len;
        }
    }
    if (start > 0) {
        memmove(c->buf, c->buf + start, c->len - start);
        c->len -= start;
    }
}

static int on_flush_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)usec;
    Capture *c = userdata;
    sd_event_source_unref(s);
    c->flush_timer = NULL;
    process_buffer(c, 1);                           /* a final line without newline */
    return 0;
}

static void drain(Capture *c) {
    for (;;) {
        if (c->len >= sizeof(c->buf))
            process_buffer(c, 1);
        ssize_t n = read(c->rfd, c->buf + c->len, sizeof(c->buf) - c->len);
        if (n <= 0)
            break;
        c->len += (size_t)n;
        process_buffer(c, 0);
    }
    if (c->len > 0 && !c->flush_timer && event) {
        uint64_t now;
        if (sd_event_now(event, CLOCK_MONOTONIC, &now) >= 0 &&
            sd_event_add_time(event, &c->flush_timer, CLOCK_MONOTONIC, now + 250000, 50000, on_flush_timer, c) < 0)
            c->flush_timer = NULL;
    }
}

static int on_readable(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)s; (void)fd; (void)revents;
    drain(userdata);
    return 0;
}

void logging_prepare(const Unit *unit) {
    if (!logging_unit_captures(unit))
        return;
    Capture *c = find_capture(unit->name);
    if (!c) {
        c = calloc(1, sizeof(*c));
        if (!c)
            return;
        snprintf(c->unit_name, sizeof(c->unit_name), "%s", unit->name);
        c->file_fd = c->syslog_fd = -1;
        int p[2];
        if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) {
            free(c);
            return;
        }
        c->rfd = p[0];
        c->wfd = fcntl(p[1], F_DUPFD_CLOEXEC, 3);   /* keep it clear of the streams the child replaces */
        close(p[1]);
        if (c->wfd < 0) {
            close(c->rfd);
            free(c);
            return;
        }
        if (event && sd_event_add_io(event, &c->source, c->rfd, EPOLLIN, on_readable, c) < 0)
            c->source = NULL;
        c->next = captures;
        captures = c;
    }

    /* (re)read the settings: instances reuse unit slots, and the unit may have been reloaded */
    const char *name = unit->syslog_identifier[0] ? unit->syslog_identifier : NULL;
    if (name)
        snprintf(c->ident, sizeof(c->ident), "%s", name);
    else {
        const char *base = strrchr(unit->name, '/');
        base = base ? base + 1 : unit->name;
        snprintf(c->ident, sizeof(c->ident), "%.63s", base);
        char *dot = strrchr(c->ident, '.');
        if (dot && strcmp(dot, ".service") == 0)
            *dot = '\0';
    }
    for (char *p = c->ident; *p; p++)
        if (*p == '/')
            *p = '_';
    c->to_syslog = strncasecmp(unit->standard_output, "syslog", 6) == 0 || strncasecmp(unit->standard_error, "syslog", 6) == 0;
    c->to_console = strstr(unit->standard_output, "+console") || strstr(unit->standard_error, "+console");
    int v = logging_parse_level(unit->syslog_level);
    c->level = v >= 0 ? v : 6;
    v = logging_parse_facility(unit->syslog_facility);
    c->facility = v >= 0 ? v : 3;
    v = logging_parse_level(unit->log_level_max);
    c->level_max = v >= 0 ? v : 7;
    c->level_prefix = !unit->syslog_level_prefix_no;
}

int logging_child_fd(const Unit *unit) {
    Capture *c = unit ? find_capture(unit->name) : NULL;
    return c ? c->wfd : -1;
}

void logging_shutdown(void) {
    while (captures) {
        Capture *c = captures;
        captures = c->next;
        drain(c);
        process_buffer(c, 1);
        if (c->source) sd_event_source_unref(c->source);
        if (c->flush_timer) sd_event_source_unref(c->flush_timer);
        close(c->rfd);
        close(c->wfd);
        if (c->file_fd >= 0) close(c->file_fd);
        if (c->syslog_fd >= 0) close(c->syslog_fd);
        free(c);
    }
}
