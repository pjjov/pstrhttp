/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Streaming `multipart/form-data` parser (RFC 7578, RFC 2046).

    Input arrives in chunks of any size, down to one byte; the parser
    keeps no copy of the body. Only a prefix of the delimiter can be
    pending between chunks, and it is replayed from the delimiter itself.
    Part headers are bounded (`PSTRHTTP__MP_LINE_MAX` per line,
    `PSTRHTTP__MP_HEADERS_MAX` per part) and only `Content-Disposition`
    and `Content-Type` are kept. The input is hostile: no recursion, no
    unbounded buffers, and every malformed construct is EBADMSG.

    Events, in order, for each part: `data` calls with `length > 0`, then
    one call with `length == 0`; the part's strings stay valid until the
    end of that last call. Nothing else is reported: the preamble and the
    epilogue are dropped.
*/

#ifndef PSTRHTTP_MULTIPART_H
#define PSTRHTTP_MULTIPART_H

#include <pstring/http.h>

#include <allocator.h>
#include <stdbool.h>
#include <stddef.h>

/** Longest boundary (RFC 2046) and delimiter (`\r\n--` + boundary). */
#define PSTRHTTP__MP_BOUNDARY_MAX 70
#define PSTRHTTP__MP_DELIM_MAX (PSTRHTTP__MP_BOUNDARY_MAX + 4)

/** Longest part header line, and all header bytes of one part. */
#define PSTRHTTP__MP_LINE_MAX 1024
#define PSTRHTTP__MP_HEADERS_MAX 8192

/** Receives the parts; returns 0 or an errno code, which stops the
    parser and is returned by `feed`. */
typedef int(pstrhttp__mp_fn)(
    void *user,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
);

struct pstrhttp__mp {
    pstrhttp__mp_fn *fn;
    void *user;
    allocator_t *alloc; /** Part strings; an arena, never freed one by one */

    char delim[PSTRHTTP__MP_DELIM_MAX];
    unsigned char fail[PSTRHTTP__MP_DELIM_MAX + 1]; /** KMP failure links */
    size_t delimLength;
    size_t matched; /** Delimiter bytes matched (and held back) */

    int state;
    int error; /** Sticky */

    /* Headers of the current part. */
    char line[PSTRHTTP__MP_LINE_MAX];
    size_t lineLength;
    size_t headerBytes;
    bool hasDisposition;
    pstring_t name, filename, contentType;
    struct pstrhttp_part part;
};

/** Reads the boundary from a `Content-Type` value and prepares `mp`.
    Errors: ENOTSUP (not `multipart/form-data`), EBADMSG (missing or
    invalid boundary). */
int pstrhttp__mp_init(
    struct pstrhttp__mp *mp,
    const char *contentType,
    size_t length,
    allocator_t *alloc,
    pstrhttp__mp_fn *fn,
    void *user
);

/** Parses a chunk. Returns 0, EBADMSG, ENOMEM or the callback's error;
    after an error every call returns it again. */
int pstrhttp__mp_feed(struct pstrhttp__mp *mp, const char *data, size_t length);

/** Ends the input: EBADMSG unless the closing delimiter was seen. */
int pstrhttp__mp_finish(struct pstrhttp__mp *mp);

/** Parses one `; name=value` parameter (token or quoted string) from
    `*in`/`*left`, skipping whitespace. Returns 1 with slices of the input
    in `name` and `value` (a quoted value still has its backslash
    escapes, `*quoted` is set), 0 at the end, -1 if malformed. */
int pstrhttp__mp_param(
    const char **in,
    size_t *left,
    const char **name,
    size_t *nameLength,
    const char **value,
    size_t *valueLength,
    bool *quoted
);

#endif /* PSTRHTTP_MULTIPART_H */
