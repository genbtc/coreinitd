/* OnCalendar= parsing and next-elapse computation (UTC so the result does not depend on the timezone),
 * and time span parsing. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "calendar.h"

static int failures;

static time_t utc(int y, int mo, int d, int h, int mi, int s) {
    struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = s };
    return timegm(&t);
}

static void expect_next(const char *spec, time_t after, time_t want) {
    CalendarSpec c;
    time_t got = 0;
    int r = calendar_parse(spec, &c);
    if (r < 0) { printf("FAIL: '%s' did not parse\n", spec); failures++; return; }
    r = calendar_next(&c, after, &got);
    if (r < 0 || got != want) {
        struct tm g, w;
        gmtime_r(&got, &g); gmtime_r(&want, &w);
        printf("FAIL: '%s': got %04d-%02d-%02d %02d:%02d:%02d (r=%d), wanted %04d-%02d-%02d %02d:%02d:%02d\n", spec,
               g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec, r,
               w.tm_year + 1900, w.tm_mon + 1, w.tm_mday, w.tm_hour, w.tm_min, w.tm_sec);
        failures++;
    }
}

static void expect_bad(const char *spec) {
    CalendarSpec c;
    if (calendar_parse(spec, &c) >= 0) { printf("FAIL: '%s' should not parse\n", spec); failures++; }
}

static void expect_span(const char *text, uint64_t want) {
    uint64_t got = 0;
    if (parse_timespan_usec(text, &got) < 0 || got != want) {
        printf("FAIL: span '%s' = %llu, wanted %llu\n", text, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

int main(void) {
    time_t base = utc(2026, 12, 23, 10, 30, 15);      /* a Wednesday */

    expect_next("*-*-* *:*:*  UTC", base, base + 1);
    expect_next("*:0/15 UTC", base, utc(2026, 12, 23, 10, 45, 0));
    expect_next("hourly UTC", base, utc(2026, 12, 23, 11, 0, 0));
    expect_next("daily UTC", base, utc(2026, 12, 24, 0, 0, 0));
    expect_next("minutely UTC", base, utc(2026, 12, 23, 10, 31, 0));
    expect_next("weekly UTC", base, utc(2026, 12, 28, 0, 0, 0));          /* next Monday */
    expect_next("monthly UTC", base, utc(2027, 1, 1, 0, 0, 0));
    expect_next("yearly UTC", base, utc(2027, 1, 1, 0, 0, 0));
    expect_next("quarterly UTC", base, utc(2027, 1, 1, 0, 0, 0));
    expect_next("semiannually UTC", base, utc(2027, 1, 1, 0, 0, 0));
    expect_next("12:00 UTC", base, utc(2026, 12, 23, 12, 0, 0));
    expect_next("09:00 UTC", base, utc(2026, 12, 24, 9, 0, 0));
    expect_next("Sat 03:30 UTC", base, utc(2026, 12, 26, 3, 30, 0));
    expect_next("Mon..Fri *-*-* 18:00:00 UTC", base, utc(2026, 12, 23, 18, 0, 0));
    expect_next("Sat,Sun 00:00 UTC", base, utc(2026, 12, 26, 0, 0, 0));
    expect_next("Sat..Mon 00:00 UTC", base, utc(2026, 12, 26, 0, 0, 0));
    expect_next("2027-03-04 05:06:07 UTC", base, utc(2027, 3, 4, 5, 6, 7));
    expect_next("*-02-29 00:00 UTC", base, utc(2028, 2, 29, 0, 0, 0));      /* leap day */
    expect_next("*-*-31 12:00 UTC", utc(2026, 4, 1, 0, 0, 0), utc(2026, 5, 31, 12, 0, 0));
    expect_next("*-*~1 00:00 UTC", base, utc(2026, 12, 31, 0, 0, 0));       /* last day of the month */
    expect_next("*-*~1 00:00 UTC", utc(2027, 1, 1, 0, 0, 0), utc(2027, 1, 31, 0, 0, 0));
    expect_next("*-*-1,15 06:00 UTC", base, utc(2027, 1, 1, 6, 0, 0));
    expect_next("*-*-1..5 06:00 UTC", utc(2026, 12, 3, 7, 0, 0), utc(2026, 12, 4, 6, 0, 0));
    expect_next("*-1/3-01 00:00 UTC", base, utc(2027, 1, 1, 0, 0, 0));      /* Jan, Apr, Jul, Oct */
    expect_next("*:0/20:30 UTC", base, utc(2026, 12, 23, 10, 40, 30));
    expect_next("2040-01-01 UTC", base, utc(2040, 1, 1, 0, 0, 0));
    expect_next("10:30:16 UTC", base, utc(2026, 12, 23, 10, 30, 16));       /* the very next second */
    expect_next("10:30:15 UTC", base, utc(2026, 12, 24, 10, 30, 15));       /* strictly after */

    expect_bad("");
    expect_bad("garbage");
    expect_bad("25:00");
    expect_bad("*-13-01");
    expect_bad("*-*-32");
    expect_bad("Fun 00:00");
    expect_bad("12:00 Mars/Olympus");
    expect_bad("*:*:60");
    expect_bad("*-*-* 10:00 extra tokens here too many more");

    CalendarSpec never;
    time_t t;
    if (calendar_parse("*-02-31 00:00 UTC", &never) == 0 && calendar_next(&never, base, &t) != -ENOENT) {
        printf("FAIL: Feb 31 should never elapse\n"); failures++;
    }

    expect_span("90", 90000000ULL);
    expect_span("5s", 5000000ULL);
    expect_span("5min", 300000000ULL);
    expect_span("1h 30min", 5400000000ULL);
    expect_span("2.5s", 2500000ULL);
    expect_span("0.6", 600000ULL);
    expect_span("100ms", 100000ULL);
    expect_span("1d", 86400000000ULL);
    expect_span("1w", 604800000000ULL);
    uint64_t v;
    if (parse_timespan_usec("fast", &v) >= 0 || parse_timespan_usec("5 parsecs", &v) >= 0 || parse_timespan_usec("", &v) >= 0) {
        printf("FAIL: bad spans accepted\n"); failures++;
    }

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("calendar: ok\n");
    return 0;
}
