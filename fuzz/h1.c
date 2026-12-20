/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libFuzzer target for the HTTP/1.1 request parser.

    Input: one byte of chunk size, whose top bit picks the parser, then
    the bytes of a request head or of a chunked body. Either is parsed
    whole and in chunks, with the same outcome. An accepted head must be
    free of everything that makes requests ambiguous. */

#include "proto/h1.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define HEAD_MAX 4096

static void check(int ok) {
    if (!ok)
        abort();
}

static int scan(
    struct pstrhttp__h1_scan *s, const char *in, size_t length, size_t chunk
) {
    size_t have = 0;
    int rc = PSTRHTTP__H1_MORE;

    pstrhttp__h1_scan_init(s, HEAD_MAX);
    while (rc == PSTRHTTP__H1_MORE && have < length) {
        have = length - have < chunk ? length : have + chunk;
        rc = pstrhttp__h1_scan(s, in, have);
    }
    return rc;
}

static int named(const pstring_t *s, const char *lower) {
    if (pstrlen(s) != strlen(lower))
        return 0;
    for (size_t i = 0; i < pstrlen(s); i++) {
        if ((pstrbuf(s)[i] | 0x20) != lower[i])
            return 0;
    }
    return 1;
}

static void inside(const pstring_t *s, const char *head, size_t length) {
    check(pstrbuf(s) >= head && pstrbuf(s) + pstrlen(s) <= head + length);
    for (size_t i = 0; i < pstrlen(s); i++)
        check(!strchr("\r\n", pstrbuf(s)[i])); /* NUL as well */
}

static void fuzz_head(const char *in, size_t length, size_t chunk) {
    static struct pstrhttp__h1_request req;
    struct pstrhttp__h1_scan a, b;
    size_t hosts = 0, lengths = 0, codings = 0;
    char *head;
    int rc;

    rc = scan(&a, in, length, length ? length : 1);
    check(rc == scan(&b, in, length, chunk));
    check(a.pos == b.pos && a.start == b.start && a.pos <= HEAD_MAX);
    if (rc != PSTRHTTP__H1_DONE)
        return;

    /* An exact copy, so reading past it is caught. */
    length = a.pos - a.start;
    head = malloc(length);
    check(head != NULL);
    memcpy(head, in + a.start, length);

    rc = pstrhttp__h1_parse(&req, head, length);
    check(rc == PSTRHTTP__H1_DONE || (rc >= 400 && rc < 600));
    if (rc == PSTRHTTP__H1_DONE) {
        inside(&req.method, head, length);
        inside(&req.target, head, length);
        check(pstrlen(&req.method) && pstrlen(&req.target));
        check(
            pstrbuf(&req.target)[0] == '/' || named(&req.method, "connect")
            || pstrlen(&req.target) == 1
        );
        check(req.count <= PSTRHTTP__H1_HEADERS_MAX);
        for (size_t i = 0; i < req.count; i++) {
            inside(&req.names[i], head, length);
            inside(&req.values[i], head, length);
            check(pstrlen(&req.names[i]) > 0);
            hosts += named(&req.names[i], "host");
            lengths += named(&req.names[i], "content-length");
            codings += named(&req.names[i], "transfer-encoding");
        }
        check(hosts == 1 || (hosts == 0 && req.minor == 0));
        check(req.hasLength == (lengths > 0));
        check(req.chunked == (codings > 0) && codings <= 1);
        check(!req.chunked || (req.minor && !req.hasLength));
    }
    free(head);
}

static int decode(
    const char *in,
    size_t length,
    size_t chunk,
    char *out,
    size_t *n,
    size_t *pos
) {
    struct pstrhttp__h1_chunked d = { 0 };
    int rc = PSTRHTTP__H1_MORE;

    *n = *pos = 0;
    while (rc == PSTRHTTP__H1_MORE && *pos < length) {
        size_t left = length - *pos, used, got;
        const char *data;

        if (left > chunk)
            left = chunk;
        rc = pstrhttp__h1_chunked_next(&d, in + *pos, left, &used, &data, &got);
        check(used <= left && got <= used);
        check(used > 0);
        if (got)
            memcpy(out + *n, data, got);
        *n += got;
        *pos += used;
    }
    return rc;
}

static void fuzz_chunked(const char *in, size_t length, size_t chunk) {
    char *a = malloc(length + 1), *b = malloc(length + 1);
    size_t an, bn, ap, bp;
    int rc;

    check(a && b);
    rc = decode(in, length, length ? length : 1, a, &an, &ap);
    check(rc == decode(in, length, chunk, b, &bn, &bp));
    check(an == bn && ap == bp && memcmp(a, b, an) == 0);
    free(a);
    free(b);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t chunk;

    if (size < 1)
        return 0;
    chunk = (size_t)(data[0] & 0x7F) % 32 + 1;
    if (data[0] & 0x80)
        fuzz_chunked((const char *)data + 1, size - 1, chunk);
    else
        fuzz_head((const char *)data + 1, size - 1, chunk);
    return 0;
}
