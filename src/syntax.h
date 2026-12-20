/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Slices and the pieces of HTTP syntax that several parsers need.

    Everything is inline: a fuzz target compiles one parser and nothing
    else. Case-insensitive means ASCII letters only, as HTTP defines it.
    `pstrcaseequal` folds Unicode, so it would take U+212A (the Kelvin
    sign) for a `k`.
*/

#ifndef PSTRHTTP_SYNTAX_H
#define PSTRHTTP_SYNTAX_H

#include <pstring/core.h>

#include <allocator.h>
#include <cpolyfill/ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Strings */

/** Returns a slice of `length` bytes; empty if `data` is NULL. */
static inline pstring_t pstrhttp__slice(const char *data, size_t length) {
    pstring_t out = { 0 };

    pstrwrapb(&out, (char *)data, length, length);
    return out;
}

/** Copies `length` bytes into memory of `alloc`, NUL-terminated, and
    makes `out` a slice of the copy. Returns 0 or ENOMEM. */
static inline int pstrhttp__copy(
    allocator_t *alloc, pstring_t *out, const char *data, size_t length
) {
    char *copy = allocate(alloc, length + 1);

    if (!copy)
        return ENOMEM;
    if (length)
        memcpy(copy, data, length);
    copy[length] = '\0';
    *out = pstrhttp__slice(copy, length);
    return 0;
}

/** Compares ignoring case. */
static inline bool pstrhttp__iequal(
    const char *a, size_t aLength, const char *b, size_t bLength
) {
    if (aLength != bLength)
        return false;
    for (size_t i = 0; i < aLength; i++) {
        if (pf_tolower(a[i]) != pf_tolower(b[i]))
            return false;
    }
    return true;
}

/** Compares with a NUL-terminated `text`, ignoring case. */
static inline bool pstrhttp__same(
    const char *data, size_t length, const char *text
) {
    return pstrhttp__iequal(data, length, text, strlen(text));
}

/** Compares a string ignoring case, for header names. */
static inline bool pstrhttp__casecmp(
    const pstring_t *a, const char *b, size_t length
) {
    return pstrhttp__iequal(pstrbuf(a), pstrlen(a), b, length);
}

/* Characters */

static inline bool pstrhttp__is_space(char c) { return c == ' ' || c == '\t'; }

/** Letters, digits and the characters of `others`. */
static inline bool pstrhttp__is_alnum_or(char c, const char *others) {
    return pf_isalnum(c) || (c && strchr(others, c));
}

/** Token characters (RFC 9110, 5.6.2). */
static inline bool pstrhttp__is_tchar(char c) {
    return pstrhttp__is_alnum_or(c, "!#$%&'*+-.^_`|~");
}

/** What a field value may hold: visible characters, whitespace and
    obs-text. Other controls, CR, LF and NUL among them, are out. */
static inline bool pstrhttp__is_text(char c) {
    unsigned char u = (unsigned char)c;
    return (u >= 0x20 && u != 0x7F) || u == '\t';
}

/** Checks a whole token, which isn't empty. */
static inline bool pstrhttp__is_token(const char *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (!pstrhttp__is_tchar(data[i]))
            return false;
    }
    return length > 0;
}

/** Checks a whole field value, which may be empty. */
static inline bool pstrhttp__is_value(const char *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (!pstrhttp__is_text(data[i]))
            return false;
    }
    return true;
}

/* Values */

/** Moves both ends inwards past spaces and tabs. */
static inline void pstrhttp__trim(const char **start, const char **end) {
    while (*start < *end && pstrhttp__is_space(**start))
        ++*start;
    while (*end > *start && pstrhttp__is_space((*end)[-1]))
        --*end;
}

/** Steps through a comma-separated list between `*in` and `end`. Returns
    false after the last element, else sets `item` to it, trimmed. Empty
    elements are skipped; quoted strings aren't known. */
static inline bool pstrhttp__next_item(
    const char **in, const char *end, pstring_t *item
) {
    while (*in < end) {
        const char *start = *in,
                   *stop = memchr(start, ',', (size_t)(end - start));

        *in = stop ? stop + 1 : end;
        if (!stop)
            stop = end;
        pstrhttp__trim(&start, &stop);
        if (stop > start) {
            *item = pstrhttp__slice(start, (size_t)(stop - start));
            return true;
        }
    }
    return false;
}

/** Reads a decimal number: digits only, no sign, list or whitespace.
    Returns false if it isn't one or doesn't fit. */
static inline bool pstrhttp__number(
    const char *data, size_t length, uint64_t *out
) {
    uint64_t n = 0;

    for (size_t i = 0; i < length; i++) {
        unsigned digit = (unsigned)(data[i] - '0');

        if (!pf_isdigit(data[i]) || n > (UINT64_MAX - digit) / 10)
            return false;
        n = n * 10 + digit;
    }
    *out = n;
    return length > 0;
}

/* Percent-encoding */

/** Decodes the escape that starts at the `%` in `data`. Returns the byte,
    or -1 if fewer than three bytes are left or they aren't one. */
static inline int pstrhttp__unescape(const char *data, size_t left) {
    int hi, lo;

    if (left < 3)
        return -1;
    hi = pf_digit_value(data[1], 16);
    lo = pf_digit_value(data[2], 16);
    return hi < 0 || lo < 0 ? -1 : hi << 4 | lo;
}

/** Characters besides letters and digits that a path holds as they are. */
#define PSTRHTTP__PATH_SAFE "/-._~!$&'()*+,;=:@"

/** Writes `c` to `out`, escaped unless it is a letter, a digit or in
    `safe`. Returns the end of it, at most three bytes further. */
static inline char *pstrhttp__escape(char *out, char c, const char *safe) {
    static const char digits[] = "0123456789ABCDEF";
    unsigned char u = (unsigned char)c;

    if (pstrhttp__is_alnum_or(c, safe)) {
        *out++ = c;
    } else {
        *out++ = '%';
        *out++ = digits[u >> 4];
        *out++ = digits[u & 15];
    }
    return out;
}

#endif /* PSTRHTTP_SYNTAX_H */
