/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Path patterns and request path normalization. */

#ifndef PSTRHTTP_PATH_H
#define PSTRHTTP_PATH_H

#include <pstring/core.h>

#include <stdbool.h>
#include <stddef.h>

/** One piece of a parsed path pattern. */
enum pstrhttp__segment_kind {
    PSTRHTTP__SEG_STATIC,
    PSTRHTTP__SEG_PARAM, /** `:name` */
    PSTRHTTP__SEG_REST,  /** `*name` */
};

/** Steps through the segments of a pattern or a normalized path.
    `*rest` is the input left to read, a slice. Returns 1 and sets `seg`
    (a slice of the input) for each segment, 0 at the end. */
int pstrhttp__next_segment(pstring_t *rest, pstring_t *seg);

/** Checks one pattern segment and returns its kind, setting `name` to
    the parameter name (or the segment for static ones). Returns -1 if
    the segment is invalid, with a reason in `*why`. */
int pstrhttp__segment_parse(
    const pstring_t *seg, pstring_t *name, const char **why
);

/** Checks a prefix or route path given to a builder. Returns 0, or
    EINVAL with a reason in `*why`. `allowRest` allows a final `*name`. */
int pstrhttp__pattern_check(
    const char *pattern, size_t length, bool allowRest, const char **why
);

/** Normalizes the path of a request target into `out`, which must hold
    `length + 1` bytes: drops the query, percent-decodes, removes empty
    and `.` segments, resolves `..` and drops the trailing slash. The
    result starts with `/`, is NUL-terminated, and its length goes to
    `*outLength`.
    Errors: EINVAL (not origin-form, bad escape, NUL, encoded `/`, `..`
    above the root). */
int pstrhttp__path_normalize(
    char *out, size_t *outLength, const char *target, size_t length
);

#endif /* PSTRHTTP_PATH_H */
