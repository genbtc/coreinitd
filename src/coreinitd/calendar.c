// calendar.c — OnCalendar= expressions and systemd-style time spans
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "calendar.h"

/* ---- parsing ---------------------------------------------------------------------------------- */

static int parse_int(const char **p, int *out) {
    if (!isdigit((unsigned char)**p))
        return -1;
    long v = 0;
    while (isdigit((unsigned char)**p)) {
        v = v * 10 + (**p - '0');
        if (v > 100000)
            return -1;
        (*p)++;
    }
    *out = (int)v;
    return 0;
}

/* One comma separated list of  *  N  N..M  with an optional  /STEP . */
static int parse_field(const char *text, int min, int max, CalField *f) {
    memset(f, 0, sizeof(*f));
    const char *p = text;
    if (!*p)
        return -1;
    while (1) {
        if (f->n >= CAL_MAX_COMPONENTS)
            return -1;
        CalComponent c = { min, max, 1 };
        int open_ended = 0;                /* "*" or a bare number: with /STEP it runs to the maximum */
        if (*p == '*') {
            p++;
        } else {
            int lo;
            if (parse_int(&p, &lo) < 0)
                return -1;
            c.lo = c.hi = lo;
            open_ended = 1;
            if (p[0] == '.' && p[1] == '.') {
                p += 2;
                if (parse_int(&p, &c.hi) < 0)
                    return -1;
                open_ended = 0;
            }
        }
        if (*p == '/') {
            p++;
            if (parse_int(&p, &c.step) < 0 || c.step < 1)
                return -1;
            if (open_ended)
                c.hi = max;                /* "5/10" means 5, 15, 25, ... */
        }
        if (c.lo < min || c.hi > max || c.lo > c.hi)
            return -1;
        /* a plain "*" is "any" */
        f->c[f->n++] = c;
        if (*p == ',') { p++; continue; }
        if (*p == '\0')
            break;
        return -1;
    }
    if (f->n == 1 && f->c[0].lo == min && f->c[0].hi == max && f->c[0].step == 1)
        f->n = 0;                     /* matches everything */
    return 0;
}

static int field_matches(const CalField *f, int v) {
    if (f->n == 0)
        return 1;
    for (int i = 0; i < f->n; i++)
        if (v >= f->c[i].lo && v <= f->c[i].hi && (v - f->c[i].lo) % f->c[i].step == 0)
            return 1;
    return 0;
}

static const char *const dow_names[7] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };

static int dow_index(const char *s, size_t len) {
    if (len < 3)
        return -1;
    for (int i = 0; i < 7; i++) {
        size_t full = 0;
        static const char *const fulls[7] = { "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday" };
        full = strlen(fulls[i]);
        if (len == 3 && strncasecmp(s, dow_names[i], 3) == 0)
            return i;
        if (len == full && strncasecmp(s, fulls[i], len) == 0)
            return i;
    }
    return -1;
}

static int parse_dow(const char *text, unsigned *mask) {
    const char *p = text;
    *mask = 0;
    while (*p) {
        const char *s = p;
        while (isalpha((unsigned char)*p)) p++;
        int a = dow_index(s, (size_t)(p - s)), b = a;
        if (a < 0)
            return -1;
        if (p[0] == '.' && p[1] == '.') {
            p += 2;
            s = p;
            while (isalpha((unsigned char)*p)) p++;
            b = dow_index(s, (size_t)(p - s));
            if (b < 0)
                return -1;
        }
        /* weeks run Monday..Sunday: walk from a to b, wrapping */
        for (int d = a; ; d = (d + 1) % 7) {
            *mask |= 1u << d;
            if (d == b)
                break;
        }
        if (*p == ',') { p++; if (!*p) return -1; continue; }
        if (*p) return -1;
    }
    return *mask ? 0 : -1;
}

static int parse_date(const char *text, CalendarSpec *c) {
    char buf[96];
    if (strlen(text) >= sizeof(buf))
        return -1;
    strcpy(buf, text);

    char *tilde = strchr(buf, '~');
    if (tilde) {
        *tilde = '\0';
        const char *p = tilde + 1;
        int n;
        if (parse_int(&p, &n) < 0 || *p || n < 1 || n > 31)
            return -1;
        c->days_from_end |= 1u << n;
    }

    char *parts[3];
    int np = 0;
    for (char *s = buf; ; ) {
        if (np >= 3)
            return -1;
        parts[np++] = s;
        char *dash = strchr(s, '-');
        if (!dash)
            break;
        *dash = '\0';
        s = dash + 1;
    }
    char *y = NULL, *m, *d = NULL;
    if (tilde) {
        if (np == 3) { y = parts[0]; m = parts[1]; }
        else if (np == 2) { m = parts[0]; }
        else return -1;
    } else {
        if (np == 3) { y = parts[0]; m = parts[1]; d = parts[2]; }
        else if (np == 2) { m = parts[0]; d = parts[1]; }
        else return -1;
    }
    if (y && parse_field(y, 1970, 2200, &c->year) < 0)
        return -1;
    if (parse_field(m, 1, 12, &c->month) < 0)
        return -1;
    if (d && parse_field(d, 1, 31, &c->day) < 0)
        return -1;
    return 0;
}

static int parse_time(const char *text, CalendarSpec *c) {
    char buf[64];
    if (strlen(text) >= sizeof(buf))
        return -1;
    strcpy(buf, text);
    char *parts[3];
    int np = 0;
    for (char *s = buf; ; ) {
        if (np >= 3)
            return -1;
        parts[np++] = s;
        char *colon = strchr(s, ':');
        if (!colon)
            break;
        *colon = '\0';
        s = colon + 1;
    }
    if (np < 2)
        return -1;
    if (parse_field(parts[0], 0, 23, &c->hour) < 0 || parse_field(parts[1], 0, 59, &c->minute) < 0)
        return -1;
    if (np == 3) {
        if (parse_field(parts[2], 0, 59, &c->second) < 0)
            return -1;
    } else if (parse_field("0", 0, 59, &c->second) < 0)
        return -1;
    return 0;
}

int calendar_parse(const char *text, CalendarSpec *out) {
    if (!text || !out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));

    char buf[160];
    if (strlen(text) >= sizeof(buf))
        return -EINVAL;
    strcpy(buf, text);

    /* shortcuts */
    char *t = buf;
    while (isspace((unsigned char)*t)) t++;
    for (char *e = t + strlen(t); e > t && isspace((unsigned char)e[-1]); ) *--e = '\0';
    static const struct { const char *name, *expansion; } shortcuts[] = {
        { "minutely", "*-*-* *:*:00" }, { "hourly", "*-*-* *:00:00" }, { "daily", "*-*-* 00:00:00" },
        { "weekly", "Mon *-*-* 00:00:00" }, { "monthly", "*-*-01 00:00:00" },
        { "quarterly", "*-01,04,07,10-01 00:00:00" }, { "semiannually", "*-01,07-01 00:00:00" },
        { "yearly", "*-01-01 00:00:00" }, { "annually", "*-01-01 00:00:00" },
    };
    {
        size_t wl = strcspn(t, " \t");
        for (size_t i = 0; i < sizeof(shortcuts) / sizeof(shortcuts[0]); i++)
            if (strlen(shortcuts[i].name) == wl && strncasecmp(t, shortcuts[i].name, wl) == 0) {
                char rest[160];
                snprintf(rest, sizeof(rest), "%s", t + wl);
                if (snprintf(buf, sizeof(buf), "%s%s", shortcuts[i].expansion, rest) >= (int)sizeof(buf))
                    return -EINVAL;
                t = buf;
                break;
            }
    }

    char *tok[6];
    int nt = 0;
    for (char *s = strtok(t, " \t"); s; s = strtok(NULL, " \t")) {
        if (nt >= 6)
            return -EINVAL;
        tok[nt++] = s;
    }
    if (nt == 0)
        return -EINVAL;

    if (strcasecmp(tok[nt - 1], "UTC") == 0) {
        out->utc = 1;
        nt--;
    }
    int i = 0, have_date = 0, have_time = 0;
    if (i < nt && isalpha((unsigned char)tok[i][0])) {
        if (parse_dow(tok[i++], &out->dow_mask) < 0)
            return -EINVAL;
    }
    if (i < nt && !strchr(tok[i], ':')) {
        if (parse_date(tok[i++], out) < 0)
            return -EINVAL;
        have_date = 1;
    }
    if (i < nt) {
        if (parse_time(tok[i++], out) < 0)
            return -EINVAL;
        have_time = 1;
    }
    if (i != nt)
        return -EINVAL;
    (void)have_date;
    if (!have_time && (parse_field("0", 0, 23, &out->hour) < 0 || parse_field("0", 0, 59, &out->minute) < 0 ||
                       parse_field("0", 0, 59, &out->second) < 0))
        return -EINVAL;
    return 0;
}

/* ---- next elapse ------------------------------------------------------------------------------ */

static int days_in_month(int year, int month) {
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        return 29;
    return d[month - 1];
}

/* Day of week of a civil date (0 = Sunday). */
static int weekday(int y, int m, int d) {
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3)
        y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

static int first_match(const CalField *f, int from, int max) {
    for (int v = from; v <= max; v++)
        if (field_matches(f, v))
            return v;
    return -1;
}

int calendar_next(const CalendarSpec *c, time_t after, time_t *next) {
    time_t start = after + 1;
    struct tm tm;
    if (c->utc ? !gmtime_r(&start, &tm) : !localtime_r(&start, &tm))
        return -ENOENT;

    int sy = tm.tm_year + 1900, sm = tm.tm_mon + 1, sd = tm.tm_mday;
    int sh = tm.tm_hour, smin = tm.tm_min, ss = tm.tm_sec;

    for (int y = sy; y <= sy + 200; y++) {
        if (!field_matches(&c->year, y))
            continue;
        for (int m = (y == sy ? sm : 1); m <= 12; m++) {
            if (!field_matches(&c->month, m))
                continue;
            int dim = days_in_month(y, m);
            for (int d = (y == sy && m == sm ? sd : 1); d <= dim; d++) {
                if (!field_matches(&c->day, d))
                    continue;
                if (c->days_from_end && !(c->days_from_end & (1u << (dim - d + 1))))
                    continue;
                if (c->dow_mask && !(c->dow_mask & (1u << weekday(y, m, d))))
                    continue;

                int first_day = (y == sy && m == sm && d == sd);
                for (int h = first_day ? sh : 0; h <= 23; h++) {
                    h = first_match(&c->hour, h, 23);
                    if (h < 0)
                        break;
                    int m0 = (first_day && h == sh) ? smin : 0;
                    for (int mi = m0; mi <= 59; mi++) {
                        mi = first_match(&c->minute, mi, 59);
                        if (mi < 0)
                            break;
                        int s0 = (first_day && h == sh && mi == smin) ? ss : 0;
                        int s = first_match(&c->second, s0, 59);
                        if (s < 0)
                            continue;
                        struct tm r = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d,
                                        .tm_hour = h, .tm_min = mi, .tm_sec = s, .tm_isdst = -1 };
                        time_t t = c->utc ? timegm(&r) : mktime(&r);
                        if (t != (time_t)-1 && t > after) {
                            *next = t;
                            return 0;
                        }
                    }
                }
            }
        }
    }
    return -ENOENT;
}

/* ---- time spans ------------------------------------------------------------------------------- */

int parse_timespan_usec(const char *text, uint64_t *out) {
    if (!text || !out)
        return -EINVAL;
    const char *p = text;
    while (isspace((unsigned char)*p)) p++;
    if (!*p)
        return -EINVAL;
    if (strcasecmp(p, "infinity") == 0) {
        *out = UINT64_MAX;
        return 0;
    }

    static const struct { const char *unit; double usec; } units[] = {
        { "usec", 1 }, { "us", 1 }, { "msec", 1e3 }, { "ms", 1e3 },
        { "seconds", 1e6 }, { "second", 1e6 }, { "sec", 1e6 }, { "s", 1e6 },
        { "minutes", 60e6 }, { "minute", 60e6 }, { "min", 60e6 }, { "m", 60e6 },
        { "hours", 3600e6 }, { "hour", 3600e6 }, { "hr", 3600e6 }, { "h", 3600e6 },
        { "days", 86400e6 }, { "day", 86400e6 }, { "d", 86400e6 },
        { "weeks", 7 * 86400e6 }, { "week", 7 * 86400e6 }, { "w", 7 * 86400e6 },
        { "months", 2629800e6 }, { "month", 2629800e6 }, { "M", 2629800e6 },
        { "years", 31557600e6 }, { "year", 31557600e6 }, { "y", 31557600e6 },
    };
    double total = 0;
    while (*p) {
        char *end;
        if (!isdigit((unsigned char)*p) && *p != '.')
            return -EINVAL;
        double v = strtod(p, &end);
        if (end == p || v < 0)
            return -EINVAL;
        p = end;
        while (isspace((unsigned char)*p)) p++;
        double mult = 1e6;                          /* bare numbers are seconds */
        if (isalpha((unsigned char)*p)) {
            const char *s = p;
            while (isalpha((unsigned char)*p)) p++;
            size_t len = (size_t)(p - s);
            int found = 0;
            for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++)
                if (strlen(units[i].unit) == len && strncmp(units[i].unit, s, len) == 0) {
                    mult = units[i].usec;
                    found = 1;
                    break;
                }
            if (!found)
                return -EINVAL;
        }
        total += v * mult;
        while (isspace((unsigned char)*p)) p++;
        if (total > 1.8e19)
            return -EINVAL;
    }
    *out = (uint64_t)total;
    return 0;
}
