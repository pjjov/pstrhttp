/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Path patterns and request path normalization. Both work on untrusted
    or user-supplied input: bounded loops, no recursion, no allocation. */

#include "core/path.h"
#include "proto/syntax.h"

#include <errno.h>

int pstrhttp__next_segment(pstring_t *rest, pstring_t *seg) {
    char *buf = pstrbuf(rest);
    size_t len = pstrlen(rest), start = 0, end;

    while (start < len && buf[start] == '/')
        start++;

    if (start == len) {
        *rest = pstrhttp__slice(buf + len, 0);
        return 0;
    }

    end = start;
    while (end < len && buf[end] != '/')
        end++;

    *seg = pstrhttp__slice(buf + start, end - start);
    *rest = pstrhttp__slice(buf + end, len - end);
    return 1;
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
            if (!pstrhttp__is_alnum_or(buf[i], "_")) {
                *why = "parameter names may only contain letters, digits "
                       "and '_'";
                return -1;
            }
        }
        *name = pstrhttp__slice(buf + 1, len - 1);
        return kind;
    }

    if ((len == 1 && buf[0] == '.')
        || (len == 2 && buf[0] == '.' && buf[1] == '.')) {
        *why = "'.' and '..' segments never match a normalized path";
        return -1;
    }

    *name = pstrhttp__slice(buf, len);
    return kind;
}

int pstrhttp__pattern_check(
    const char *pattern, size_t length, bool allowRest, const char **why
) {
    pstring_t rest, seg, name;

    rest = pstrhttp__slice(pattern, length);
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

/* Decodes the segment at `*in` into `out`, and moves `*in` to its end.
   Returns the decoded length, or -1. */
static ptrdiff_t decode_segment(char *out, const char **in, const char *end) {
    const char *r = *in;
    size_t w = 0;

    while (r < end && *r != '/') {
        int c = (unsigned char)*r;
        size_t used = 1;

        if (c == '%') {
            c = pstrhttp__unescape(r, (size_t)(end - r));
            used = 3;
        }
        if (c <= 0 || c == '/')
            return -1;
        out[w++] = (char)c;
        r += used;
    }
    *in = r;
    return (ptrdiff_t)w;
}

int pstrhttp__path_normalize(
    char *out, size_t *outLength, const char *target, size_t length
) {
    const char *r = target, *end = target + length;
    size_t w = 0;

    if (length == 0 || target[0] != '/')
        return EINVAL;

    /* The path ends at the query or fragment. */
    for (const char *p = target; p < end; p++) {
        if (*p == '?' || *p == '#')
            end = p;
    }

    /* Each segment is written as "/" plus its decoded bytes. Decoding
       never grows it, so the output stays behind the input and `out`
       needs `length + 1`. */
    for (;;) {
        char *segment;
        ptrdiff_t n;

        while (r < end && *r == '/')
            r++;
        if (r == end)
            break;

        out[w] = '/';
        segment = out + w + 1;
        n = decode_segment(segment, &r, end);
        if (n < 0)
            return EINVAL;

        if (n == 1 && segment[0] == '.')
            continue;
        if (n == 2 && segment[0] == '.' && segment[1] == '.') {
            /* Back to the slash before the last segment. */
            if (w == 0)
                return EINVAL;
            while (out[--w] != '/')
                ;
            continue;
        }
        w += 1 + (size_t)n;
    }

    if (w == 0)
        out[w++] = '/';

    out[w] = '\0';
    *outLength = w;
    return 0;
}
