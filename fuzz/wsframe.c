/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libFuzzer target for the WebSocket frame parser.

    Input: one byte of chunk size, one of message limit, then client
    frames. The frames are parsed whole and in chunks; both runs must
    report the same events, result and close code. Every text message and
    close reason reported must be valid UTF-8, and no message may exceed
    the limit. */

#include "proto/wsframe.h"

#include <allocator_std.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct log {
    unsigned char text[1 << 16];
    size_t length;
    size_t max;
};

static void put(struct log *l, const void *data, size_t n) {
    if (n > sizeof(l->text) - l->length)
        n = sizeof(l->text) - l->length;
    memcpy(l->text + l->length, data, n);
    l->length += n;
}

static int record(void *user, int opcode, const char *data, size_t n) {
    struct log *l = user;
    unsigned char op = (unsigned char)opcode;

    if (opcode == PSTRHTTP__WS_TEXT || opcode == PSTRHTTP__WS_BINARY) {
        if (n > l->max)
            abort();
        if (opcode == PSTRHTTP__WS_TEXT && !pstrhttp__utf8_valid(data, n))
            abort();
    } else if (opcode == PSTRHTTP__WS_CLOSE) {
        const char *reason;
        size_t reasonLength;
        int code;

        if (!pstrhttp__wsf_close_parse(data, n, &code, &reason, &reasonLength))
            abort();
    } else if (opcode != PSTRHTTP__WS_PING && opcode != PSTRHTTP__WS_PONG) {
        abort();
    } else if (n > PSTRHTTP__WS_CONTROL_MAX) {
        abort();
    }

    put(l, &op, 1);
    put(l, &n, sizeof(n));
    put(l, data, n);
    return 0;
}

static int run(
    const char *in, size_t length, size_t chunk, struct log *l, int *code
) {
    struct pstrhttp__wsf p;
    int rc;

    l->length = 0;
    if (pstrhttp__wsf_init(&p, l->max, &standard_allocator, record, l))
        return -1;
    rc = 0;
    for (size_t off = 0; !rc && off < length; off += chunk)
        rc = pstrhttp__wsf_feed(
            &p, in + off, length - off < chunk ? length - off : chunk
        );
    *code = p.closeCode;
    pstrhttp__wsf_free(&p);
    return rc;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static struct log whole, chunked;
    size_t chunk, length;
    const char *in;
    int a, b, codeA, codeB;

    if (size < 2)
        return 0;
    chunk = (size_t)data[0] % 16 + 1;
    whole.max = chunked.max = (size_t)data[1] * 64;
    in = (const char *)data + 2;
    length = size - 2;

    a = run(in, length, length ? length : 1, &whole, &codeA);
    b = run(in, length, chunk, &chunked, &codeB);

    if (a != b || codeA != codeB || whole.length != chunked.length
        || memcmp(whole.text, chunked.text, whole.length) != 0)
        abort();
    return 0;
}
