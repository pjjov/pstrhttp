/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libFuzzer target for the multipart parser.

    Input: one byte of chunk size, a `Content-Type` value up to the first
    newline, then the body. The body is parsed whole and in chunks, and
    both runs must report the same events and the same result. */

#include "proto/multipart.h"

#include <allocator_arena.h>
#include <allocator_std.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct log {
    char text[1 << 16];
    size_t length;
    int inPart;
};

static void put(struct log *l, const void *data, size_t n) {
    if (n > sizeof(l->text) - l->length)
        n = sizeof(l->text) - l->length;
    memcpy(l->text + l->length, data, n);
    l->length += n;
}

static int record(
    void *user, const struct pstrhttp_part *part, const char *data, size_t n
) {
    struct log *l = user;

    /* Part strings are read on each part's first call; ASan checks
       they are still valid. */
    if (!l->inPart) {
        put(l, pstrbuf(part->name), pstrlen(part->name));
        put(l, "|", 1);
        if (part->filename)
            put(l, pstrbuf(part->filename), pstrlen(part->filename));
        put(l, "|", 1);
        if (part->contentType)
            put(l, pstrbuf(part->contentType), pstrlen(part->contentType));
        put(l, "|", 1);
        l->inPart = 1;
    }
    put(l, data, n);
    put(l, n ? "." : "$", 1);
    if (!n)
        l->inPart = 0;
    return 0;
}

static int run(
    const char *type,
    size_t typeLength,
    const char *body,
    size_t length,
    size_t chunk,
    struct log *l
) {
    struct pstrhttp__mp mp;
    arena_allocator_t arena = { 0 };
    int rc;

    l->length = 0;
    l->inPart = 0;
    arena_allocator_init(&arena, &standard_allocator);
    rc = pstrhttp__mp_init(&mp, type, typeLength, &arena.alloc, record, l);
    for (size_t off = 0; !rc && off < length; off += chunk)
        rc = pstrhttp__mp_feed(
            &mp, body + off, length - off < chunk ? length - off : chunk
        );
    if (!rc)
        rc = pstrhttp__mp_finish(&mp);
    arena_allocator_free(&arena);
    return rc;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static struct log whole, chunked;
    const char *type, *body, *nl;
    size_t chunk, typeLength, length;
    int a, b;

    if (size < 1)
        return 0;
    chunk = (size_t)data[0] % 16 + 1;
    type = (const char *)data + 1;
    nl = memchr(type, '\n', size - 1);
    if (!nl)
        return 0;
    typeLength = (size_t)(nl - type);
    body = nl + 1;
    length = size - 1 - typeLength - 1;

    a = run(type, typeLength, body, length, length ? length : 1, &whole);
    b = run(type, typeLength, body, length, chunk, &chunked);

    /* Callbacks see different chunk boundaries, so compare the events
       with data runs merged: drop the `.` separators. */
    if (a != b)
        abort();
    if (!a) {
        size_t i = 0, j = 0;
        while (i < whole.length || j < chunked.length) {
            while (i < whole.length && whole.text[i] == '.')
                i++;
            while (j < chunked.length && chunked.text[j] == '.')
                j++;
            if (i == whole.length || j == chunked.length)
                break;
            if (whole.text[i++] != chunked.text[j++])
                abort();
        }
        if ((i < whole.length) != (j < chunked.length))
            abort();
    }
    return 0;
}
