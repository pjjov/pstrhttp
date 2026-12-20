/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libFuzzer target for the FastCGI parser.

    Input: one byte of chunk size, whose top bit picks the parser, then
    either records, read whole and in chunks with the same outcome, or the
    variables of a request. What an accepted one holds must be free of
    anything that could end a header line. */

#include "proto/fcgi.h"

#include <stdlib.h>
#include <string.h>

static void check(int ok) {
    if (!ok)
        abort();
}

/* Writes what the reader reports to `out`, joining pieces of a record. */
static size_t read_all(
    const char *in, size_t length, size_t chunk, char *out, int *result
) {
    struct pstrhttp__fcgi_reader r = { 0 };
    size_t pos = 0, have = 0, n = 0;
    int rc, fresh = 0;

    for (;;) {
        const char *data;
        size_t used, got, before = r.left;

        rc = pstrhttp__fcgi_next(&r, in + pos, have - pos, &used, &data, &got);
        check(used <= have - pos && got <= used);
        pos += used;
        /* The header may be taken before any of the content is here. */
        fresh |= !before && (r.left || !rc);
        if (rc == PSTRHTTP__FCGI_MORE) {
            if (have == length)
                break;
            have = length - have < chunk ? length : have + chunk;
            continue;
        }
        if (rc)
            break;
        check(used > 0);
        check(data >= in && data + got <= in + pos);
        if (fresh) {
            fresh = 0;
            out[n++] = (char)r.type;
            out[n++] = (char)(r.id >> 8);
            out[n++] = (char)r.id;
        }
        memcpy(out + n, data, got);
        n += got;
    }
    *result = rc;
    return n;
}

static void fuzz_records(const char *in, size_t length, size_t chunk) {
    char *a = malloc(length + 1), *b = malloc(length + 1);
    int ra, rb;
    size_t na, nb;

    check(a && b);
    na = read_all(in, length, length ? length : 1, a, &ra);
    nb = read_all(in, length, chunk, b, &rb);
    check(ra == rb && na == nb && memcmp(a, b, na) == 0);
    free(a);
    free(b);
}

static void clean(const pstring_t *s) {
    for (size_t i = 0; i < pstrlen(s); i++)
        check(!strchr("\r\n", pstrbuf(s)[i])); /* NUL as well */
}

static void fuzz_params(const char *in, size_t length) {
    static struct pstrhttp__fcgi_request req;
    char *copy = malloc(length ? length : 1);
    char *text = malloc(PSTRHTTP__FCGI_TEXT(length));
    int rc;

    check(copy && text);
    memcpy(copy, in, length);
    rc = pstrhttp__fcgi_parse(&req, copy, length, text);
    check(rc == 0 || rc == 400 || rc == 431);
    if (!rc) {
        check(pstrlen(&req.method) && pstrlen(&req.target));
        check(req.count <= PSTRHTTP__FCGI_HEADERS_MAX);
        check(!(req.unsized && req.hasLength));
        clean(&req.method);
        clean(&req.target);
        for (size_t i = 0; i < req.count; i++) {
            check(pstrlen(&req.names[i]) > 0);
            check(!memchr(pstrbuf(&req.names[i]), ':', pstrlen(&req.names[i])));
            clean(&req.names[i]);
            clean(&req.values[i]);
        }
    }
    free(copy);
    free(text);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    if (data[0] & 0x80)
        fuzz_params((const char *)data + 1, size - 1);
    else
        fuzz_records(
            (const char *)data + 1, size - 1, (size_t)(data[0] & 0x1F) + 1
        );
    return 0;
}
