/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTTP dates (RFC 9110, 5.6.7).
*/

#include "http/file.h"

#include <cpolyfill/ctype.h>
#include <cpolyfill/time.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char days[7][4] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};
static const char months[12][4] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

void pstrhttp__http_date(time_t t, char out[64]) {
    struct tm tm;

    if (!pf_gmtime_r(&t, &tm)) {
        t = 0;
        pf_gmtime_r(&t, &tm);
    }
    snprintf(
        out,
        64,
        "%s, %02d %s %04d %02d:%02d:%02d GMT",
        days[tm.tm_wday % 7],
        tm.tm_mday,
        months[tm.tm_mon % 12],
        tm.tm_year + 1900,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec
    );
}

/* Reads `n` digits. */
static bool digits(const char *s, int n, int *out) {
    *out = 0;
    for (int i = 0; i < n; i++) {
        if (!pf_isdigit(s[i]))
            return false;
        *out = *out * 10 + (s[i] - '0');
    }
    return true;
}

bool pstrhttp__parse_date(const pstring_t *value, time_t *out) {
    const char *s = pstrbuf(value);
    struct tm tm = { 0 };
    int month = -1, year, day, hour, min, sec;

    if (pstrlen(value) != 29 || memcmp(s + 3, ", ", 2) != 0 || s[7] != ' '
        || s[11] != ' ' || s[16] != ' ' || s[19] != ':' || s[22] != ':'
        || memcmp(s + 25, " GMT", 4) != 0)
        return false;

    for (int i = 0; i < 12; i++) {
        if (memcmp(s + 8, months[i], 3) == 0)
            month = i;
    }
    if (month < 0 || !digits(s + 5, 2, &day) || !digits(s + 12, 4, &year)
        || !digits(s + 17, 2, &hour) || !digits(s + 20, 2, &min)
        || !digits(s + 23, 2, &sec) || day < 1 || day > 31 || hour > 23
        || min > 59 || sec > 60)
        return false;

    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    *out = pf_timegm(&tm);
    return *out != (time_t)-1;
}
