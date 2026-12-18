/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI 1.0 parsing, application side, without I/O.

    - `pstrhttp__fcgi_next` takes the records of a connection apart, fed
      in pieces of any size.
    - `pstrhttp__fcgi_pair` reads name-value pairs.
    - `pstrhttp__fcgi_parse` makes a request of the CGI variables
      (RFC 3875) in the PARAMS stream.

    The other side is a web server, but much of what it sends comes from
    its clients, so this is as strict and bounded as the HTTP parser.
*/

#ifndef PSTRHTTP_FCGI_H
#define PSTRHTTP_FCGI_H

#include <pstring/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Record types. */
enum {
    PSTRHTTP__FCGI_BEGIN_REQUEST = 1,
    PSTRHTTP__FCGI_ABORT_REQUEST = 2,
    PSTRHTTP__FCGI_END_REQUEST = 3,
    PSTRHTTP__FCGI_PARAMS = 4,
    PSTRHTTP__FCGI_STDIN = 5,
    PSTRHTTP__FCGI_STDOUT = 6,
    PSTRHTTP__FCGI_DATA = 8,
    PSTRHTTP__FCGI_GET_VALUES = 9,
    PSTRHTTP__FCGI_GET_VALUES_RESULT = 10,
    PSTRHTTP__FCGI_UNKNOWN_TYPE = 11,
};

/** Values of `protocolStatus` in END_REQUEST. */
enum {
    PSTRHTTP__FCGI_COMPLETE = 0,
    PSTRHTTP__FCGI_CANT_MPX = 1,
    PSTRHTTP__FCGI_OVERLOADED = 2,
    PSTRHTTP__FCGI_UNKNOWN_ROLE = 3,
};

#define PSTRHTTP__FCGI_RESPONDER 1
#define PSTRHTTP__FCGI_KEEP_CONN 1

#define PSTRHTTP__FCGI_HEADER 8
#define PSTRHTTP__FCGI_CONTENT_MAX 65535

/** Longest content of a record that isn't part of a stream. */
#define PSTRHTTP__FCGI_CONTROL_MAX 1024

/** Most header fields in a request; more get 431. */
#define PSTRHTTP__FCGI_HEADERS_MAX 128

/** Writes a record header to `out`, without padding. */
void pstrhttp__fcgi_header(char *out, int type, unsigned id, size_t length);

/* ------------------------------------------------------------------------ */
/* Records                                                                  */
/* ------------------------------------------------------------------------ */

/** Zero-initialize to start. */
struct pstrhttp__fcgi_reader {
    int type;
    unsigned id;
    size_t left;    /** Content of the current record still to come */
    size_t padding; /** To skip after it */
};

/** Results of `pstrhttp__fcgi_next`. */
enum {
    PSTRHTTP__FCGI_RECORD = 0,
    PSTRHTTP__FCGI_MORE = -1,   /** Call again with what follows */
    PSTRHTTP__FCGI_BROKEN = -2, /** Not FastCGI 1 */
};

/** Finds the next record, or piece of one: `r->type` and `r->id` say
    which. PARAMS, STDIN and DATA records come in pieces as they arrive,
    or empty (`*length == 0`) at the end of the stream; the others only
    whole. `*used` gets the bytes consumed, `*data` a slice of `in`. */
int pstrhttp__fcgi_next(
    struct pstrhttp__fcgi_reader *r,
    const char *in,
    size_t inLength,
    size_t *used,
    const char **data,
    size_t *length
);

/* ------------------------------------------------------------------------ */
/* Variables                                                                */
/* ------------------------------------------------------------------------ */

/** Takes a name-value pair off the front of `*in`, as slices. Returns
    false if it isn't complete. */
bool pstrhttp__fcgi_pair(
    const char **in, size_t *length, pstring_t *name, pstring_t *value
);

/** Writes a pair, whose lengths must be below 128. Returns its size. */
size_t pstrhttp__fcgi_put(char *out, const char *name, const char *value);

struct pstrhttp__fcgi_request {
    /* Slices of the variables, or of `text`. */
    pstring_t method;
    pstring_t target;
    pstring_t names[PSTRHTTP__FCGI_HEADERS_MAX];
    pstring_t values[PSTRHTTP__FCGI_HEADERS_MAX];
    size_t count;

    pstring_t remoteAddr; /** `REMOTE_ADDR` as sent */
    bool secure;          /** `HTTPS`, or `REQUEST_SCHEME` */
    bool unsized;         /** A body follows, of unknown size */
    bool hasLength;
    uint64_t length; /** `CONTENT_LENGTH`, if `hasLength` */
};

/** Bytes of `text` needed for variables of `length` bytes. */
#define PSTRHTTP__FCGI_TEXT(length) (4 * (length) + 1)

/** Reads a request from the content of the PARAMS stream. Header names,
    and the target if the server sends no `REQUEST_URI`, are written to
    `text`. Returns 0, or the status to refuse the request with. */
int pstrhttp__fcgi_parse(
    struct pstrhttp__fcgi_request *req,
    const char *params,
    size_t length,
    char *text
);

#endif /* PSTRHTTP_FCGI_H */
