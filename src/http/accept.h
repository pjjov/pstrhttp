/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Lists with qualities: `Accept` and `Accept-Encoding`. */

#ifndef PSTRHTTP_ACCEPT_H
#define PSTRHTTP_ACCEPT_H

#include "proto/syntax.h"

/** One element, such as `text/html;level=1;q=0.5`. */
struct pstrhttp__accept {
    pstring_t name; /** What precedes the parameters */
    int quality;    /** 0 to 1000 */
};

/** Parses `0.123` to 123. Returns -1 if it isn't a valid quality. */
static inline int pstrhttp__quality(const char *s, const char *end) {
    int value, scale = 100;

    if (s == end || (*s != '0' && *s != '1'))
        return -1;
    value = (*s++ - '0') * 1000;
    if (s == end)
        return value;
    if (*s++ != '.')
        return -1;
    for (; s < end; s++, scale /= 10) {
        if (!pf_isdigit(*s) || !scale)
            return -1;
        value += (*s - '0') * scale;
    }
    return value <= 1000 ? value : -1;
}

/** Steps through a list like `pstrhttp__next_item`. Elements with an invalid
    quality are skipped. */
static inline bool pstrhttp__next_accept(
    const char **in, const char *end, struct pstrhttp__accept *out
) {
    pstring_t item;

    while (pstrhttp__next_item(in, end, &item)) {
        const char *s = pstrbuf(&item), *stop = s + pstrlen(&item);
        const char *semi = memchr(s, ';', (size_t)(stop - s));
        const char *nameEnd = semi ? semi : stop;

        out->quality = 1000;
        while (semi && out->quality >= 0) {
            const char *param = semi + 1, *paramEnd, *eq;

            semi = memchr(param, ';', (size_t)(stop - param));
            paramEnd = semi ? semi : stop;
            pstrhttp__trim(&param, &paramEnd);
            eq = memchr(param, '=', (size_t)(paramEnd - param));
            if (eq && pstrhttp__same(param, (size_t)(eq - param), "q"))
                out->quality = pstrhttp__quality(eq + 1, paramEnd);
        }
        if (out->quality < 0)
            continue;

        pstrhttp__trim(&s, &nameEnd);
        out->name = pstrhttp__slice(s, (size_t)(nameEnd - s));
        return true;
    }
    return false;
}

#endif /* PSTRHTTP_ACCEPT_H */
