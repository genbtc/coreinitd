// calendar.h — OnCalendar= expressions and systemd-style time spans
#ifndef COREINITD_CALENDAR_H
#define COREINITD_CALENDAR_H

#include <stdint.h>
#include <time.h>

#define CAL_MAX_COMPONENTS 16

typedef struct { int lo, hi, step; } CalComponent;
typedef struct { CalComponent c[CAL_MAX_COMPONENTS]; int n; } CalField;   /* n == 0: any value */

typedef struct {
    CalField year, month, day, hour, minute, second;
    unsigned dow_mask;       /* bit n set = tm_wday n (0 = Sunday); 0 = any weekday */
    unsigned days_from_end;  /* bit n set = n-th day from the end of the month (1 = last day) */
    int utc;                 /* evaluate in UTC instead of local time */
} CalendarSpec;

/* Parses "[DOW] [[YYYY-]MM-DD] [HH:MM[:SS]] [UTC]" with * , .. / lists, ranges and steps, plus the
 * shortcuts minutely hourly daily weekly monthly quarterly semiannually yearly annually.
 * Returns 0, or -EINVAL. */
int calendar_parse(const char *text, CalendarSpec *out);

/* The first matching time strictly after `after` (whole seconds). Returns 0, or -ENOENT if there is none
 * in the next ~200 years. */
int calendar_next(const CalendarSpec *spec, time_t after, time_t *next);

/* "5min", "1h 30min", "2.5s", "90" (seconds), "infinity" (UINT64_MAX). Result in microseconds.
 * Returns 0, or -EINVAL. */
int parse_timespan_usec(const char *text, uint64_t *out);

#endif
