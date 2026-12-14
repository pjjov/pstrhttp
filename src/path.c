/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Path patterns and request path normalization. Both work on untrusted
    or user-supplied input: bounded loops, no recursion, no allocation. */

#include "internal.h"

#include <errno.h>

int pstrhttp__next_segment(pstring_t *rest, pstring_t *seg) {
    char *buf = pstrbuf(rest);
    size_t len = pstrlen(rest), start = 0, end;

    while (start < len && buf[start] == '/')
        start++;

    if (start == len) {
        pstrwrapb(rest, buf + len, 0, 0);
        return 0;
    }

    end = start;
    while (end < len && buf[end] != '/')
        end++;

    pstrwrapb(seg, buf + start, end - start, end - start);
    pstrwrapb(rest, buf + end, len - end, len - end);
    return 1;
}

static bool is_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_';
}

int pstrhttp__segment_parse(
    const pstring_t *seg, pstring_t *name, const char **why
) {
    char *buf = pstrbuf(seg);
    size_t len = pstrlen(seg);
    int kind = PSTRHTTP__SEG_STATIC;

    if (len == 0) {
        *why = "empty segment";
        return -1;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c < 0x20 || c == 0x7f || c == '?' || c == '#' || c == '%') {
            *why = "patterns can't contain control characters, '?', '#' "
                   "or '%' (they match decoded paths)";
            return -1;
        }
    }

    if (buf[0] == ':' || buf[0] == '*') {
        kind = buf[0] == ':' ? PSTRHTTP__SEG_PARAM : PSTRHTTP__SEG_REST;

        if (len == 1) {
            *why = "parameter without a name";
            return -1;
        }
        for (size_t i = 1; i < len; i++) {
            if (!is_name_char(buf[i])) {
                *why = "parameter names may only contain letters, digits "
                       "and '_'";
                return -1;
            }
        }
        pstrwrapb(name, buf + 1, len - 1, len - 1);
        return kind;
    }

    if ((len == 1 && buf[0] == '.')
        || (len == 2 && buf[0] == '.' && buf[1] == '.')) {
        *why = "'.' and '..' segments never match a normalized path";
        return -1;
    }

    pstrwrapb(name, buf, len, len);
    return kind;
}

int pstrhttp__pattern_check(
    const char *pattern, size_t length, bool allowRest, const char **why
) {
    pstring_t rest, seg, name;

    pstrwrapb(&rest, (char *)pattern, length, length);
    while (pstrhttp__next_segment(&rest, &seg)) {
        int kind = pstrhttp__segment_parse(&seg, &name, why);

        if (kind < 0)
            return EINVAL;

        if (kind == PSTRHTTP__SEG_REST) {
            pstring_t after;

            if (!allowRest) {
                *why = "'*' parameters are only allowed at the end of a "
                       "route path";
                return EINVAL;
            }
            if (pstrhttp__next_segment(&rest, &after)) {
                *why = "a '*' parameter must be the last segment";
                return EINVAL;
            }
        }
    }

    return 0;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int pstrhttp__path_normalize(
    char *out, size_t *outLength, const char *target, size_t length
) {
    size_t r = 0, w = 0;

    if (length == 0 || target[0] != '/')
        return EINVAL;

    /* The path ends at the query or fragment. */
    for (size_t i = 0; i < length; i++) {
        if (target[i] == '?' || target[i] == '#') {
            length = i;
            break;
        }
    }

    /* Each segment is written as "/" plus its decoded bytes. Decoding
       never grows it, so `w <= r` holds and `out` needs `length + 1`. */
    while (r < length) {
        size_t mark = w, start;

        while (r < length && target[r] == '/')
            r++;
        if (r == length)
            break;

        out[w++] = '/';
        start = w;

        while (r < length && target[r] != '/') {
            char c = target[r++];

            if (c == '%') {
                int hi, lo;

                if (r + 2 > length)
                    return EINVAL;
                hi = hex_value(target[r]);
                lo = hex_value(target[r + 1]);
                if (hi < 0 || lo < 0)
                    return EINVAL;
                r += 2;

                c = (char)(hi << 4 | lo);
                if (c == '\0' || c == '/')
                    return EINVAL;
            } else if (c == '\0') {
                return EINVAL;
            }

            out[w++] = c;
        }

        if (w - start == 1 && out[start] == '.') {
            w = mark;
        } else if (
            w - start == 2 && out[start] == '.' && out[start + 1] == '.'
        ) {
            w = mark;
            if (w == 0)
                return EINVAL;
            while (out[w - 1] != '/')
                w--;
            w--;
        }
    }

    if (w == 0)
        out[w++] = '/';

    out[w] = '\0';
    *outLength = w;
    return 0;
}
