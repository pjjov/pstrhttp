/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Multipart parser: events, chunk independence, malformed input, and
    multipart routes through dispatch. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include "proto/multipart.h"

#include <allocator_std.h>
#include <cpolyfill/errno.h>
#include <errno.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CT "multipart/form-data; boundary=XyZ"

/* Records events as `[name|filename|type]data...$` per part. */
struct log {
    char text[16384];
    size_t length;
    bool inPart;
    int failAt; /** Fail the n-th data call with EPERM, if > 0 */
    int calls;
};

static void put(struct log *l, const char *data, size_t n) {
    if (n > sizeof(l->text) - 1 - l->length)
        n = sizeof(l->text) - 1 - l->length;
    memcpy(l->text + l->length, data, n);
    l->length += n;
    l->text[l->length] = '\0';
}

static void put_str(struct log *l, const pstring_t *s) {
    if (s)
        put(l, pstrbuf(s), pstrlen(s));
    else
        put(l, "-", 1);
}

static int record(
    void *user, const struct pstrhttp_part *part, const char *data, size_t n
) {
    struct log *l = user;

    if (l->failAt && ++l->calls == l->failAt)
        return EPERM;

    if (!l->inPart) {
        put(l, "[", 1);
        put_str(l, part->name);
        put(l, "|", 1);
        put_str(l, part->filename);
        put(l, "|", 1);
        put_str(l, part->contentType);
        put(l, "]", 1);
        l->inPart = true;
    }
    if (n == 0) {
        put(l, "$", 1);
        l->inPart = false;
    } else {
        put(l, data, n);
    }
    return 0;
}

/* Parses `body` in chunks of `chunk` bytes (0: all at once). Returns the
   first error, and the events in `l`. Part strings go to an arena. */
static int parse(
    const char *type,
    const char *body,
    size_t length,
    size_t chunk,
    struct log *l
) {
    struct pstrhttp__mp mp;
    arena_allocator_t arena;
    int rc;

    memset(l->text, 0, sizeof(l->text));
    l->length = 0;
    l->inPart = false;
    l->calls = 0;
    arena_allocator_init(&arena, &standard_allocator);

    rc = pstrhttp__mp_init(&mp, type, strlen(type), &arena.alloc, record, l);
    if (!rc) {
        if (chunk == 0)
            chunk = length ? length : 1;
        for (size_t off = 0; !rc && off < length; off += chunk)
            rc = pstrhttp__mp_feed(
                &mp, body + off, length - off < chunk ? length - off : chunk
            );
        if (!rc)
            rc = pstrhttp__mp_finish(&mp);
    }

    arena_allocator_free(&arena);
    return rc;
}

static int parse_str(const char *body, size_t chunk, struct log *l) {
    return parse(CT, body, strlen(body), chunk, l);
}

/* ------------------------------------------------------------------------ */
/* Parser                                                                   */
/* ------------------------------------------------------------------------ */

static const char
    basic[] = "--XyZ\r\n"
              "Content-Disposition: form-data; name=\"title\"\r\n"
              "\r\n"
              "Hello\r\n"
              "--XyZ\r\n"
              "content-disposition: FORM-DATA; filename=\"a \\\"b\\\".txt\"; "
              "name=file\r\n"
              "Content-Type: text/plain\r\n"
              "X-Ignored: yes\r\n"
              "\r\n"
              "line1\r\nline2\r\n"
              "--XyZ--\r\n";

static const char basic_log
    [] = "[title|-|-]Hello$[file|a \"b\".txt|text/plain]line1\r\nline2$";

static int test_basic(int seed, int i) {
    struct log l;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(parse_str(basic, 0, &l), 0);
    PF_ASSERT_ALWAYS_STR_EQ(l.text, basic_log);

    /* Every chunk size, down to single bytes, gives the same events. */
    for (size_t chunk = 1; chunk < sizeof(basic); chunk++) {
        PF_ASSERT_ALWAYS_EQ(parse_str(basic, chunk, &l), 0);
        PF_ASSERT_ALWAYS_STR_EQ(l.text, basic_log);
    }
    return PF_TEST_PASS;
}

static int test_edges(int seed, int i) {
    struct log l;
    (void)seed, (void)i;

    /* Preamble, padding after the delimiter, epilogue. */
    PF_ASSERT_ALWAYS_EQ(
        parse_str(
            "ignored --XyZ preamble\r\n--XyZ \t\r\n"
            "Content-Disposition: form-data; name=a\r\n\r\nv\r\n"
            "--XyZ--epilogue --XyZ\r\nanything",
            0,
            &l
        ),
        0
    );
    PF_ASSERT_ALWAYS_STR_EQ(l.text, "[a|-|-]v$");

    /* Empty parts, and a part without a trailing CRLF in its value. */
    PF_ASSERT_ALWAYS_EQ(
        parse_str(
            "--XyZ\r\nContent-Disposition: form-data; name=\"\"\r\n\r\n"
            "\r\n--XyZ\r\nContent-Disposition: form-data; name=b\r\n\r\n"
            "\r\n\r\n--XyZ--",
            1,
            &l
        ),
        0
    );
    PF_ASSERT_ALWAYS_STR_EQ(l.text, "[|-|-]$[b|-|-]\r\n$");

    /* Near misses of the delimiter stay in the data, including overlaps
       that make the matcher fall back (`\r\n\r\n--XyZ`). */
    static const char
        near[] = "--XyZ\r\nContent-Disposition: form-data; name=n\r\n\r\n"
                 "\r\n--Xy\r\r\n-\r\n--X\r\n\r\n--xyz--XyZ\n--XyZ"
                 "\r\n--XyZ--";
    static const char
        near_log[] = "[n|-|-]\r\n--Xy\r\r\n-\r\n--X\r\n\r\n--xyz--XyZ\n--XyZ$";
    for (size_t chunk = 0; chunk < sizeof(near); chunk++) {
        PF_ASSERT_ALWAYS_EQ(parse_str(near, chunk, &l), 0);
        PF_ASSERT_ALWAYS_STR_EQ(l.text, near_log);
    }

    /* Boundaries may be quoted and contain spaces. */
    PF_ASSERT_ALWAYS_EQ(
        parse(
            "Multipart/Form-Data ; charset=x; boundary=\"a b:c\"",
            "--a b:c\r\nContent-Disposition: form-data; name=q\r\n\r\n1"
            "\r\n--a b:c--",
            strlen(
                "--a b:c\r\nContent-Disposition: form-data; name=q\r\n\r\n1"
                "\r\n--a b:c--"
            ),
            3,
            &l
        ),
        0
    );
    PF_ASSERT_ALWAYS_STR_EQ(l.text, "[q|-|-]1$");
    return PF_TEST_PASS;
}

static int test_content_type(int seed, int i) {
    static const char *const notMultipart[] = {
        "text/plain",
        "multipart/mixed; boundary=a",
        "multipart",
        "",
    };
    static const char *const badBoundary[] = {
        "multipart/form-data",
        "multipart/form-data; boundary=",
        "multipart/form-data; boundary=\"\"",
        "multipart/form-data; boundary=\"a \"",
        "multipart/form-data; boundary=a; boundary=b",
        "multipart/form-data; boundary=\"a\\b\"",
        "multipart/form-data; boundary=\"ab",
        "multipart/form-data; boundary=a<b",
        "multipart/form-data boundary=a",
        "multipart/form-data; =a",
        "multipart/form-data; boundary="
        "1234567890123456789012345678901234567890123456789012345678901234567890"
        "1",
    };
    struct log l;
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(notMultipart) / sizeof(*notMultipart); k++)
        PF_ASSERT_ALWAYS_EQ(parse(notMultipart[k], "", 0, 0, &l), ENOTSUP);
    for (size_t k = 0; k < sizeof(badBoundary) / sizeof(*badBoundary); k++)
        PF_ASSERT_ALWAYS_EQ(parse(badBoundary[k], "", 0, 0, &l), EBADMSG);

    /* 70 characters is the longest boundary. */
    PF_ASSERT_ALWAYS_EQ(
        parse(
            "multipart/form-data; boundary=1234567890123456789012345678901234"
            "567890123456789012345678901234567890",
            "",
            0,
            0,
            &l
        ),
        EBADMSG /* Valid type, but the empty body has no delimiter */
    );
    return PF_TEST_PASS;
}

static int test_malformed(int seed, int i) {
    static const char *const bodies[] = {
        "",      /* No delimiter */
        "--XyZ", /* Truncated */
        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\nv",
        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\nv\r\n--XyZ",
        "--XyZx\r\n", /* Junk after delimiter */
        "--XyZ-x",
        "--XyZ \tx\r\n",
        "--XyZ\rx",
        "--XyZ\r\n\r\n--XyZ--", /* No disposition */
        "--XyZ\r\nContent-Disposition: form-data\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: attachment; name=a\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a; name=b\r\n\r\n"
        "\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n"
        "Content-Disposition: form-data; name=a\r\n\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n"
        "Content-Type: a\r\nContent-Type: b\r\n\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=\"a\r\n\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a\n\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n folded\r\n\r\n"
        "\r\n--XyZ--",
        "--XyZ\r\nNo colon\r\nContent-Disposition: form-data; name=a\r\n\r\n"
        "\r\n--XyZ--",
        "--XyZ\r\n: empty name\r\n\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a\rx\r\n\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=a b\r\n\r\n\r\n--XyZ--",
    };
    struct log l;
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(bodies) / sizeof(*bodies); k++) {
        for (size_t chunk = 0; chunk < 4; chunk++) {
            if (parse_str(bodies[k], chunk, &l) != EBADMSG) {
                pf_test_log("body %zu, chunk %zu", k, chunk);
                PF_ASSERT_ALWAYS(false);
            }
        }
    }

    /* A NUL in a header, given with its length. */
    PF_ASSERT_ALWAYS_EQ(parse(CT, "--XyZ\r\nA\0: b\r\n", 14, 0, &l), EBADMSG);

    return PF_TEST_PASS;
}

static int test_limits(int seed, int i) {
    char *body = malloc(20000);
    struct log l;
    size_t n;
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS(body != NULL);

    /* One header line at the limit passes, one byte more fails. */
    n = (size_t)sprintf(body, "--XyZ\r\nX-Long: ");
    memset(body + n, 'a', PSTRHTTP__MP_LINE_MAX - 8);
    n += PSTRHTTP__MP_LINE_MAX - 8;
    n += (size_t)sprintf(
        body + n,
        "\r\nContent-Disposition: form-data; name=a\r\n\r\n\r\n--XyZ--"
    );
    PF_ASSERT_ALWAYS_EQ(parse(CT, body, n, 7, &l), 0);
    PF_ASSERT_ALWAYS_STR_EQ(l.text, "[a|-|-]$");

    n = (size_t)sprintf(body, "--XyZ\r\nX-Long: ");
    memset(body + n, 'a', PSTRHTTP__MP_LINE_MAX - 7);
    n += PSTRHTTP__MP_LINE_MAX - 7;
    n += (size_t)sprintf(body + n, "\r\n\r\n--XyZ--");
    PF_ASSERT_ALWAYS_EQ(parse(CT, body, n, 7, &l), EBADMSG);

    /* Many short header lines: the per-part total is bounded. */
    n = (size_t)sprintf(body, "--XyZ\r\n");
    while (n < PSTRHTTP__MP_HEADERS_MAX + 100)
        n += (size_t)sprintf(body + n, "X: y\r\n");
    n += (size_t)sprintf(body + n, "\r\n\r\n--XyZ--");
    PF_ASSERT_ALWAYS_EQ(parse(CT, body, n, 0, &l), EBADMSG);

    free(body);
    return PF_TEST_PASS;
}

static int test_callback_error(int seed, int i) {
    struct log l = { .failAt = 2 };
    struct pstrhttp__mp mp;
    arena_allocator_t arena;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(parse_str(basic, 0, &l), EPERM);

    /* The error sticks. */
    l.failAt = 1;
    l.calls = 0;
    arena_allocator_init(&arena, &standard_allocator);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__mp_init(&mp, CT, strlen(CT), &arena.alloc, record, &l), 0
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__mp_feed(&mp, basic, sizeof(basic) - 1), EPERM
    );
    PF_ASSERT_ALWAYS_EQ(pstrhttp__mp_feed(&mp, "x", 1), EPERM);
    PF_ASSERT_ALWAYS_EQ(pstrhttp__mp_finish(&mp), EPERM);
    arena_allocator_free(&arena);
    return PF_TEST_PASS;
}

/* Random parts whose values are made of delimiter fragments, encoded,
   then parsed in random chunks: the events must match the parts. */
static unsigned long next_random(unsigned long *state) {
    *state = *state * 6364136223846793005ul + 1442695040888963407ul;
    return *state >> 33;
}

static int test_random(int seed, int i) {
    static const char *const pieces[] = {
        "\r", "\n",  "-",        "--", "X",    "y",
        "Z",  "XyZ", "\r\n--Xy", "a",  "\r\n", "--XyZ",
    };
    static char body[8192], expect[8192];
    unsigned long state = (unsigned long)seed * 2654435761ul + (unsigned)i;
    struct log l;
    (void)i;

    for (int round = 0; round < 200; round++) {
        size_t bn = 0, en = 0, parts = 1 + next_random(&state) % 4;

        for (size_t p = 0; p < parts; p++) {
            size_t count = next_random(&state) % 12;

            bn += (size_t)sprintf(
                body + bn,
                "--XyZ\r\nContent-Disposition: form-data; name=p%zu\r\n\r\n",
                p
            );
            en += (size_t)sprintf(expect + en, "[p%zu|-|-]", p);

            for (size_t k = 0; k < count; k++) {
                const char *piece = pieces
                    [next_random(&state) % (sizeof(pieces) / sizeof(*pieces))];
                size_t n = strlen(piece);

                /* Never the whole delimiter: skip a piece that would
                   complete `\r\n--XyZ` with what precedes it. */
                memcpy(body + bn, piece, n);
                body[bn + n] = '\0';
                if (strstr(body + bn - (bn >= 8 ? 8 : bn), "\r\n--XyZ"))
                    continue;
                memcpy(expect + en, piece, n);
                bn += n;
                en += n;
            }
            bn += (size_t)sprintf(body + bn, "\r\n");
            expect[en++] = '$';
        }
        bn += (size_t)sprintf(body + bn, "--XyZ--");
        expect[en] = '\0';

        /* `\r\n--XyZ` doesn't overlap itself, so no value can end in an
           early delimiter: whole and chunked input give the parts. */
        PF_ASSERT_ALWAYS_EQ(parse(CT, body, bn, 0, &l), 0);
        PF_ASSERT_ALWAYS_STR_EQ(l.text, expect);

        size_t chunk = 1 + next_random(&state) % 9;
        PF_ASSERT_ALWAYS_EQ(parse(CT, body, bn, chunk, &l), 0);
        PF_ASSERT_ALWAYS_STR_EQ(l.text, expect);
    }
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Routes                                                                   */
/* ------------------------------------------------------------------------ */

static int route_part(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t n
) {
    pstring_t *out = pstrhttp_res_body(ctx);

    if (!part)
        return pstrcats(out, "<end>", 0) ? ENOMEM : 0;
    if (n && memchr(data, '!', n))
        return EPERM;
    if (n == 0)
        return pstrfmt(out, "%P;", part->name) ? ENOMEM : 0;
    return pstrcatb(out, data, n) ? ENOMEM : 0;
}

static int route_handler(pstrhttp_ctx_t *ctx) {
    pstrhttp_status(ctx, 200);
    return PSTRHTTP_END;
}

static int init_routes(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *r;
    (void)user;

    r = pstrhttp_route(root, PSTRHTTP_POST, "/upload", route_handler);
    pstrhttp_body_multipart(r, route_part, 400);
    return 0;
}

static int upload(
    pstrhttp_t *srv,
    const char *type,
    const char *body,
    struct pstrhttp_response *res
) {
    struct pstrhttp_header h = { "Content-Type", type };
    struct pstrhttp_request req = {
        .method = "POST",
        .url = "/upload",
        .headers = &h,
        .headerCount = type ? 1 : 0,
        .body = body,
        .bodyLength = strlen(body),
    };
    return pstrhttp_dispatch(srv, &req, res);
}

static int test_routes(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init_routes, NULL, NULL, &error);
    char big[500];
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(upload(srv, CT, basic, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "Hellotitle;line1\r\nline2file;<end>"));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(upload(srv, "text/plain", "x", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 415);
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(upload(srv, NULL, "x", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 415);
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(upload(srv, "multipart/form-data", "x", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(upload(srv, CT, "--XyZ\r\njunk\r\n\r\n", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    PF_ASSERT_ALWAYS(test_body_is(&res, "Malformed multipart body"));
    pstrhttp_response_free(&res);

    /* Truncated: the closing delimiter is missing. */
    PF_ASSERT_ALWAYS_EQ(
        upload(
            srv,
            CT,
            "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\nv",
            &res
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        upload(
            srv,
            CT,
            "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\n!"
            "\r\n--XyZ--",
            &res
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    pstrhttp_response_free(&res);

    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    PF_ASSERT_ALWAYS_EQ(upload(srv, CT, big, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 413);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

const pf_test_t multipart_tests[] = {
    { test_basic, "basic" },
    { test_edges, "edges" },
    { test_content_type, "content_type" },
    { test_malformed, "malformed" },
    { test_limits, "limits" },
    { test_callback_error, "callback_error" },
    { test_random, "random" },
    { test_routes, "routes" },
    { 0 },
};
