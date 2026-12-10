// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_calendar.c — the q calendar home: date/time arithmetic shared by the
 * literal scanner (q_parse), q_fmt display and the cast/Tok paths.  Pure
 * value functions; contracts in q_calendar.h (castcal split, 2026-07-22). */
#include "qlang/q_count.h"
#include "qlang/base/q_calendar.h"
#include "lang/cal.h"   /* ts_compose_checked — THE days+tod -> ns law */
#include <stdint.h>

/* Hinnant days_from_civil (public domain, http://howardhinnant.github.io/
 * date_algorithms.html), rebased to the kdb/base date epoch: the algorithm
 * yields days since 1970-01-01, and 2000.01.01 is unix day 10957 (the same
 * constant base temporal.c uses in the inverse direction). */
int64_t q_calendar_days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;                                    /* [0,399] */
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;   /* [0,365] */
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            /* [0,146096] */
    return era * 146097 + doe - 719468 - 10957;  /* unix days -> 2000.01.01 epoch */
}

/* kdb literal/value domain: 0001.01.01 .. 9999.12.31 (datatypes.md), real
 * month lengths, proleptic-Gregorian leap rule. */
int q_calendar_date_valid(int64_t y, int64_t m, int64_t d) {
    static const int md[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1) return 0;
    int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    return d <= md[m - 1] + ((m == 2 && leap) ? 1 : 0);
}

/* Timestamp payload composition (see q_registry.h for the contract and the
 * boundary rationale). */
int q_calendar_ts_compose_checked(int64_t days, int64_t tod_ns, int64_t* out) {
    return ts_compose_checked(days, tod_ns, out);
}
int64_t q_calendar_ts_compose(int64_t days, int64_t tod_ns) {
    int64_t ns;
    if (q_calendar_ts_compose_checked(days, tod_ns, &ns)) return ns;
    return ((__int128)days * 86400000000000LL + tod_ns) < 0 ? -INT64_MAX
                                                            : INT64_MAX;
}

/* 2000.01.01 is a Saturday, so day 0 is start day 0.
 * `week` has no base ray_temporal_extract field, so the cast keeps this q-side
 * (calendar year/mm/dd and clock hh/uu/ss decode elsewhere). */
int64_t q_calendar_week_start(int64_t days, int64_t start) {
    int64_t n = ((start % 7) + 7) % 7;
    return days - ((((days - n) % 7) + 7) % 7);
}

/* Hinnant civil_from_days (public domain), rebased 2000 the same way month_payload_as_days rebases the
 * forward walk; only the year and month are kept, plus whether the day of month was 1. */
int q_calendar_month_from_days(int64_t days, int64_t* payload) {
    int64_t  z   = days + 10957 + 719468;
    int64_t  era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t  y   = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp  = (5 * doy + 2) / 153;
    int64_t  d   = (int64_t)(doy - (153 * mp + 2) / 5 + 1);
    int64_t  m   = (int64_t)(mp < 10 ? mp + 3 : mp - 9);
    y += m <= 2;
    *payload = 12 * (y - 2000) + m - 1;
    return d == 1;
}
