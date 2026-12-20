/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTTP/1.1 message parsing (RFC 9112), server side, without I/O.

    Two incremental parts, fed in pieces of any size, and one that isn't:

    - `pstrhttp__h1_scan` looks for the end of a request head and rejects
      bytes that can't be in one as soon as they arrive.
    - `pstrhttp__h1_parse` takes the whole head apart, in place.
    - `pstrhttp__h1_chunked_next` decodes a chunked body.

    The input is hostile, and so may be a proxy in front that reads it
    differently. Whatever could be read in two ways (request smuggling) is
    refused rather than repaired: bare CR or LF, whitespace before a
    colon, folded headers, several or malformed `Host`, `Content-Length`
    next to `Transfer-Encoding`, codings other than `chunked`. Memory is
    bounded by the head limit; there is no recursion.
*/

#ifndef PSTRHTTP_H1_H
#define PSTRHTTP_H1_H

#include <pstring/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Results. Positive ones are the status to refuse the request with. */
enum {
    PSTRHTTP__H1_DONE = 0,
    PSTRHTTP__H1_MORE = -1, /** More input is needed */
};

/** Most header fields in a request; more get 431. */
#define PSTRHTTP__H1_HEADERS_MAX 128

/** Most bytes of extensions after one chunk size, and of all trailers. */
#define PSTRHTTP__H1_EXTENSION_MAX 256
#define PSTRHTTP__H1_TRAILERS_MAX 8192

/* ------------------------------------------------------------------------ */
/* Request heads                                                            */
/* ------------------------------------------------------------------------ */

struct pstrhttp__h1_scan {
    size_t max;   /** Longest head accepted */
    size_t pos;   /** Bytes scanned; at the end, the length of the head */
    size_t start; /** Where the request line begins, after empty lines */
    size_t line;  /** Start of the current line */
    size_t lines; /** Complete lines, without leading empty ones */
    bool cr;      /** The last byte was CR */
};

void pstrhttp__h1_scan_init(struct pstrhttp__h1_scan *s, size_t max);

/** Continues scanning `buf`, which starts at the same request as before
    and has `length` bytes by now. Returns DONE (the head is `s->pos`
    bytes, with the request line at `s->start`), MORE, or 400, 414 or 431.
    The result doesn't depend on how the input was split. */
int pstrhttp__h1_scan(
    struct pstrhttp__h1_scan *s, const char *buf, size_t length
);

struct pstrhttp__h1_request {
    /* Slices of the head. */
    pstring_t method;
    pstring_t target; /** Absolute-form targets lose scheme and host */
    pstring_t names[PSTRHTTP__H1_HEADERS_MAX];
    pstring_t values[PSTRHTTP__H1_HEADERS_MAX];
    size_t count;

    int minor;      /** 0 or 1; later minor versions count as 1 */
    bool keepAlive; /** From the version and `Connection` */
    bool expect;    /** `Expect: 100-continue` */
    bool chunked;
    bool hasLength;
    uint64_t length; /** `Content-Length`, if `hasLength` */
};

/** Parses a head found by `pstrhttp__h1_scan`, without leading empty
    lines, up to and including the final empty line. `head` may be
    modified: the host of an absolute-form target replaces the `Host`
    header. `Upgrade` headers of HTTP/1.0 requests are left out, as they
    mean nothing there. Returns DONE, or the status to refuse with. */
int pstrhttp__h1_parse(
    struct pstrhttp__h1_request *req, char *head, size_t length
);

/* ------------------------------------------------------------------------ */
/* Chunked bodies                                                           */
/* ------------------------------------------------------------------------ */

/** Zero-initialize to start. */
struct pstrhttp__h1_chunked {
    int state;
    uint64_t left;   /** Bytes left in the chunk */
    unsigned digits; /** Of the chunk size */
    size_t extra;    /** Bytes of extensions, then of trailers */
};

/** Decodes until it has a piece of data, the body ends or the input runs
    out. `*used` gets the bytes consumed; `*data` and `*dataLength` a slice
    of the input, empty if there is none. Returns DONE at the end of the
    body (after the trailers, which are checked and dropped), MORE to be
    called again with what follows, or 400. */
int pstrhttp__h1_chunked_next(
    struct pstrhttp__h1_chunked *d,
    const char *in,
    size_t length,
    size_t *used,
    const char **data,
    size_t *dataLength
);

#endif /* PSTRHTTP_H1_H */
