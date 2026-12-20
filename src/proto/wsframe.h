/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket framing (RFC 6455), server side, without I/O.

    The parser takes client frames in chunks of any size, down to one
    byte, and reports whole messages and control frames. The input is
    hostile: every rule a server must enforce is checked (masking, RSV
    bits, opcodes, control frame size and fragmentation, the 63-bit
    length, message size, UTF-8 of text messages and close reasons), and
    a violation stops the parser with the close code to send. Memory is
    bounded by the message limit; there is no recursion.

    The encoder writes unmasked server frame headers. The handshake
    helpers check `Sec-WebSocket-Key` and compute `Sec-WebSocket-Accept`.
*/

#ifndef PSTRHTTP_WSFRAME_H
#define PSTRHTTP_WSFRAME_H

#include "proto/syntax.h"

#include <pstring/core.h>
#include <pstring/unicode.h>

#include <allocator.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Opcodes. */
enum {
    PSTRHTTP__WS_CONT = 0x0,
    PSTRHTTP__WS_TEXT = 0x1,
    PSTRHTTP__WS_BINARY = 0x2,
    PSTRHTTP__WS_CLOSE = 0x8,
    PSTRHTTP__WS_PING = 0x9,
    PSTRHTTP__WS_PONG = 0xA,
};

/** Close codes used by the server. */
enum {
    PSTRHTTP__WS_NORMAL = 1000,
    PSTRHTTP__WS_GOING_AWAY = 1001,
    PSTRHTTP__WS_PROTOCOL = 1002,
    PSTRHTTP__WS_NO_STATUS = 1005, /** Reported only: no code was sent */
    PSTRHTTP__WS_ABNORMAL = 1006,  /** Reported only: no close frame */
    PSTRHTTP__WS_INVALID_DATA = 1007,
    PSTRHTTP__WS_POLICY = 1008, /** `open` refused the connection */
    PSTRHTTP__WS_TOO_BIG = 1009,
    PSTRHTTP__WS_INTERNAL = 1011,
};

/** Largest control frame payload, and close reason (after the code). */
#define PSTRHTTP__WS_CONTROL_MAX 125
#define PSTRHTTP__WS_REASON_MAX 123

/** Largest frame header: 2 bytes, 8 of length, 4 of mask. */
#define PSTRHTTP__WS_HEADER_MAX 14

/** Receives a complete message (TEXT or BINARY, all fragments joined) or
    a control frame (CLOSE, PING or PONG). `data` is valid during the
    call. Returns 0, or a non-zero value that stops the parser and is
    returned by `feed`. */
typedef int(pstrhttp__wsf_fn)(
    void *user, int opcode, const char *data, size_t length
);

/** Incremental UTF-8 validator: rejects overlong forms, surrogates and
    code points past U+10FFFF as soon as the offending byte arrives. */
struct pstrhttp__utf8 {
    unsigned char need;   /** Continuation bytes still expected */
    unsigned char lo, hi; /** Range of the next continuation byte */
};

/** Checks `length` more bytes. Returns false on the first invalid one. */
bool pstrhttp__utf8_feed(
    struct pstrhttp__utf8 *u, const char *data, size_t length
);

/** True if the bytes so far end on a character boundary. */
static inline bool pstrhttp__utf8_done(const struct pstrhttp__utf8 *u) {
    return u->need == 0;
}

/** Checks a whole string. */
static inline bool pstrhttp__utf8_valid(const char *data, size_t length) {
    pstring_t s = pstrhttp__slice(data, length);
    return pstrisutf8(&s) == PSTRING_TRUE;
}

struct pstrhttp__wsf {
    pstrhttp__wsf_fn *fn;
    void *user;
    allocator_t *alloc;
    size_t maxMessage;

    /* Frame header being read. */
    unsigned char header[PSTRHTTP__WS_HEADER_MAX];
    size_t headerLength; /** Bytes of `header` read */
    size_t headerNeed;   /** Bytes the header has, once known */

    /* Payload of the current frame. */
    int opcode;
    bool fin;
    unsigned char mask[4];
    uint64_t remaining;
    uint64_t position; /** Payload bytes read, for the mask */

    /* Message being assembled (TEXT or BINARY), and the UTF-8 state of a
       text message. */
    int message; /** Its opcode, 0 when none */
    pstring_t data;
    struct pstrhttp__utf8 utf8;

    /* Control frame payload. */
    char control[PSTRHTTP__WS_CONTROL_MAX];
    size_t controlLength;

    /** First error, returned again by later calls. */
    int error;
    /** Close code to send after EBADMSG or EMSGSIZE. */
    int closeCode;
};

/** Prepares a parser. Messages are kept in a buffer from `alloc` (which
    must not be an arena: the buffer grows) of at most `maxMessage`
    bytes. Returns 0 or ENOMEM. */
int pstrhttp__wsf_init(
    struct pstrhttp__wsf *p,
    size_t maxMessage,
    allocator_t *alloc,
    pstrhttp__wsf_fn *fn,
    void *user
);

void pstrhttp__wsf_free(struct pstrhttp__wsf *p);

/** Parses `length` bytes. Returns 0, EBADMSG (a protocol violation;
    `p->closeCode` is 1002 or 1007), EMSGSIZE (a message over the limit,
    1009), ENOMEM, or the non-zero result of the callback. After an error
    every call returns it again. */
int pstrhttp__wsf_feed(
    struct pstrhttp__wsf *p, const char *data, size_t length
);

/** Writes the header of an unmasked, final frame of `length` bytes.
    Returns its size (2, 4 or 10). */
size_t pstrhttp__wsf_header(unsigned char *out, int opcode, uint64_t length);

/** Checks the payload of a received close frame. Sets `*code` (1005 when
    empty) and the reason (a slice of `data`). Returns false if it is
    invalid: one byte, a code a peer may not send, or a reason that isn't
    UTF-8. */
bool pstrhttp__wsf_close_parse(
    const char *data,
    size_t length,
    int *code,
    const char **reason,
    size_t *reasonLength
);

/** True if an application may send `code` in a close frame: 1000-1003,
    1007-1014 or 3000-4999. */
bool pstrhttp__ws_code_valid(int code);

/** Length of `Sec-WebSocket-Accept`. */
#define PSTRHTTP__WS_ACCEPT_LENGTH 28

/** True if `key` is a valid `Sec-WebSocket-Key`: 16 bytes in base64. */
bool pstrhttp__ws_key_valid(const char *key, size_t length);

/** Writes the `Sec-WebSocket-Accept` value for `key`, NUL-terminated,
    to `out` (`PSTRHTTP__WS_ACCEPT_LENGTH + 1` bytes). */
void pstrhttp__ws_accept(const char *key, size_t length, char *out);

/** SHA-1 of `length` bytes into `out` (20 bytes). Only for the
    handshake: SHA-1 is broken for anything that needs collision
    resistance. */
void pstrhttp__sha1(const void *data, size_t length, unsigned char *out);

#endif /* PSTRHTTP_WSFRAME_H */
