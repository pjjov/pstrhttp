/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTTP/1.1 parsing: finding the end of a head, whole and byte by byte,
    request lines, header fields and framing, and chunked bodies. */

#include "tests.h"

#include "h1.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Heads                                                                    */
/* ------------------------------------------------------------------------ */

static char head[8192];
static struct pstrhttp__h1_request req;

/* Scans `text` in pieces of `step` bytes. */
static int scan(
    struct pstrhttp__h1_scan *s, const char *text, size_t max, size_t step
) {
    size_t length = strlen(text), have = 0;
    int rc = PSTRHTTP__H1_MORE;

    pstrhttp__h1_scan_init(s, max);
    while (rc == PSTRHTTP__H1_MORE && have < length) {
        have = length - have < step ? length : have + step;
        rc = pstrhttp__h1_scan(s, text, have);
    }
    return rc;
}

/* Scans and parses into `req`. Returns the first result that isn't
   DONE, or -2 if splitting the input changes the scan. */
static int parse(const char *text) {
    struct pstrhttp__h1_scan s, bytes;
    int rc = scan(&s, text, sizeof(head), strlen(text));

    if (rc != scan(&bytes, text, sizeof(head), 1) || s.pos != bytes.pos
        || s.start != bytes.start)
        return -2;
    if (rc)
        return rc;
    memcpy(head, text + s.start, s.pos - s.start);
    return pstrhttp__h1_parse(&req, head, s.pos - s.start);
}

static bool is(const pstring_t *s, const char *text) {
    return pstrlen(s) == strlen(text)
        && memcmp(pstrbuf(s), text, pstrlen(s)) == 0;
}

static bool field_is(size_t i, const char *name, const char *value) {
    return i < req.count && is(&req.names[i], name)
        && is(&req.values[i], value);
}

static int test_head(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(
        parse(
            "GET /a%20b?x=1 HTTP/1.1\r\nHost: example.com:80\r\n"
            "Empty:\r\nX-Pad: \t two words \t\r\nName:\xC3\xA9\r\n\r\nrest"
        ),
        0
    );
    PF_ASSERT_ALWAYS(is(&req.method, "GET"));
    PF_ASSERT_ALWAYS(is(&req.target, "/a%20b?x=1"));
    PF_ASSERT_ALWAYS_EQ(req.minor, 1);
    PF_ASSERT_ALWAYS_EQ(req.count, 4);
    PF_ASSERT_ALWAYS(field_is(0, "Host", "example.com:80"));
    PF_ASSERT_ALWAYS(field_is(1, "Empty", ""));
    PF_ASSERT_ALWAYS(field_is(2, "X-Pad", "two words"));
    PF_ASSERT_ALWAYS(field_is(3, "Name", "\xC3\xA9"));
    PF_ASSERT_ALWAYS(req.keepAlive && !req.chunked && !req.hasLength);

    /* Empty lines before a request are skipped. */
    PF_ASSERT_ALWAYS_EQ(parse("\r\n\r\nGET / HTTP/1.0\r\n\r\n"), 0);
    PF_ASSERT_ALWAYS_EQ(req.minor, 0);
    PF_ASSERT_ALWAYS(!req.keepAlive);

    PF_ASSERT_ALWAYS_EQ(parse("OPTIONS * HTTP/1.1\r\nHost:\r\n\r\n"), 0);
    PF_ASSERT_ALWAYS(is(&req.target, "*"));
    PF_ASSERT_ALWAYS_EQ(parse("CONNECT a:1 HTTP/1.1\r\nHost: a:1\r\n\r\n"), 0);
    PF_ASSERT_ALWAYS(is(&req.target, "a:1"));
    return PF_TEST_PASS;
}

static int test_malformed(int seed, int i) {
    static const struct {
        int status;
        const char *text;
    } cases[] = {
        { 400, "\x16\x03\x01" }, /* TLS to a plain port */
        { 400, "GET / HTTP/1.1\nHost: x\n\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nA: b\rc\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nA: \x01\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nA: \x7F\r\n\r\n" },
        { 400, "GET  / HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET /  HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, " GET / HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET / HTTP/1.1 \r\nHost: x\r\n\r\n" },
        { 400, "GET /\r\n\r\n" },
        { 400, "GET / http/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET / HTTP/1.10\r\nHost: x\r\n\r\n" },
        { 505, "GET / HTTP/2.0\r\nHost: x\r\n\r\n" },
        { 400, "G(T / HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET /a#b HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET /\xC3\xA9 HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET a HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET ftp://x/ HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET http:/// HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET http://u@x/ HTTP/1.1\r\nHost: x\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost : x\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\n: y\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nnothing\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nA: b\r\n c\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x\r\nHost: x\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x/y\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: x:8o\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: [::1\r\n\r\n" },
        { 400, "GET / HTTP/1.1\r\nHost: [::1]x\r\n\r\n" },
        { 417, "GET / HTTP/1.1\r\nHost: x\r\nExpect: wonders\r\n\r\n" },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        int rc = parse(cases[k].text);

        if (rc != cases[k].status) {
            fprintf(
                stderr, "# case %zu: %d, expected %d\n", k, rc, cases[k].status
            );
            PF_ASSERT_ALWAYS(!"wrong status");
        }
    }
    PF_ASSERT_ALWAYS_EQ(parse("GET / HTTP/1.1\r\nHost: x\r\n"), -1);
    return PF_TEST_PASS;
}

static int test_absolute(int seed, int i) {
    (void)seed, (void)i;

    /* The host of the target wins. */
    PF_ASSERT_ALWAYS_EQ(
        parse("GET http://a:81/p?q HTTP/1.1\r\nHost: b\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS(is(&req.target, "/p?q"));
    PF_ASSERT_ALWAYS(field_is(0, "Host", "a:81"));

    /* Without a path there is an empty one. */
    PF_ASSERT_ALWAYS_EQ(
        parse("GET HTTPS://host?q=/ HTTP/1.1\r\nHost: b\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS(is(&req.target, "/?q=/"));
    PF_ASSERT_ALWAYS(field_is(0, "Host", "host"));
    PF_ASSERT_ALWAYS_EQ(
        parse("GET http://[::1] HTTP/1.1\r\nHost: b\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS(is(&req.target, "/"));
    PF_ASSERT_ALWAYS(field_is(0, "Host", "[::1]"));
    return PF_TEST_PASS;
}

#define POST(headers) "POST / HTTP/1.1\r\nHost: x\r\n" headers "\r\n"

static int test_framing(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(
        parse(POST("content-length: 18446744073709551615\r\n")), 0
    );
    PF_ASSERT_ALWAYS(req.hasLength && req.length == UINT64_MAX);
    PF_ASSERT_ALWAYS_EQ(
        parse(POST("Content-Length: 5\r\nContent-Length: 05\r\n")), 0
    );
    PF_ASSERT_ALWAYS_EQ(req.length, 5);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Transfer-Encoding: Chunked\r\n")), 0);
    PF_ASSERT_ALWAYS(req.chunked && !req.hasLength);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Expect: 100-Continue\r\n")), 0);
    PF_ASSERT_ALWAYS(req.expect);

    /* Everything a proxy might have understood differently. */
    PF_ASSERT_ALWAYS_EQ(parse(POST("Content-Length:\r\n")), 400);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Content-Length: +5\r\n")), 400);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Content-Length: 5, 5\r\n")), 400);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Content-Length: 0x5\r\n")), 400);
    PF_ASSERT_ALWAYS_EQ(
        parse(POST("Content-Length: 18446744073709551616\r\n")), 400
    );
    PF_ASSERT_ALWAYS_EQ(
        parse(POST("Content-Length: 5\r\nContent-Length: 6\r\n")), 400
    );
    PF_ASSERT_ALWAYS_EQ(
        parse(POST("Content-Length: 5\r\nTransfer-Encoding: chunked\r\n")), 400
    );
    PF_ASSERT_ALWAYS_EQ(
        parse(POST(
            "Transfer-Encoding: chunked\r\n"
            "Transfer-Encoding: chunked\r\n"
        )),
        400
    );
    PF_ASSERT_ALWAYS_EQ(
        parse(POST("Transfer-Encoding: gzip, chunked\r\n")), 501
    );
    PF_ASSERT_ALWAYS_EQ(parse(POST("Transfer-Encoding: \"chunked\"\r\n")), 501);
    PF_ASSERT_ALWAYS_EQ(
        parse("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n"), 400
    );
    return PF_TEST_PASS;
}

static int test_connection(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(parse(POST("Connection: Close\r\n")), 0);
    PF_ASSERT_ALWAYS(!req.keepAlive);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Connection: foo ,close, bar\r\n")), 0);
    PF_ASSERT_ALWAYS(!req.keepAlive);
    PF_ASSERT_ALWAYS_EQ(parse(POST("Connection: closed\r\n")), 0);
    PF_ASSERT_ALWAYS(req.keepAlive);
    PF_ASSERT_ALWAYS_EQ(
        parse("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS(req.keepAlive);

    /* HTTP/1.0 can't upgrade. */
    PF_ASSERT_ALWAYS_EQ(
        parse("GET / HTTP/1.0\r\nUpgrade: websocket\r\nA: b\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(req.count, 1);
    PF_ASSERT_ALWAYS(field_is(0, "A", "b"));
    return PF_TEST_PASS;
}

static int test_limits(int seed, int i) {
    static const char text[] = "GET /abc HTTP/1.1\r\nHost: x\r\n\r\n";
    const size_t n = sizeof(text) - 1;
    struct pstrhttp__h1_scan s;
    char many[4096];
    size_t length;
    (void)seed, (void)i;

    for (size_t step = 1; step <= n; step += n - 1) {
        PF_ASSERT_ALWAYS_EQ(scan(&s, text, n, step), 0);
        PF_ASSERT_ALWAYS_EQ(s.pos, n);
        PF_ASSERT_ALWAYS_EQ(scan(&s, text, n - 1, step), 431);
        PF_ASSERT_ALWAYS_EQ(scan(&s, text, 10, step), 414);
    }

    for (int extra = 0; extra < 2; extra++) {
        strcpy(many, "GET / HTTP/1.1\r\nHost: x\r\n");
        length = strlen(many);
        for (int k = 1; k < PSTRHTTP__H1_HEADERS_MAX + extra; k++)
            length += (size_t)snprintf(
                many + length, sizeof(many) - length, "A: %d\r\n", k
            );
        strcpy(many + length, "\r\n");
        PF_ASSERT_ALWAYS_EQ(parse(many), extra ? 431 : 0);
    }
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Chunked bodies                                                           */
/* ------------------------------------------------------------------------ */

/* Decodes `in` in pieces of `step` bytes; the body goes to `out`, and
   `*used` gets the bytes consumed. */
static int decode(
    const char *in, size_t length, size_t step, char *out, size_t *used
) {
    struct pstrhttp__h1_chunked d = { 0 };
    size_t n = 0, pos = 0;
    int rc = PSTRHTTP__H1_MORE;

    while (rc == PSTRHTTP__H1_MORE && pos < length) {
        const char *data;
        size_t took, got;

        rc = pstrhttp__h1_chunked_next(
            &d,
            in + pos,
            length - pos < step ? length - pos : step,
            &took,
            &data,
            &got
        );
        memcpy(out + n, data, got);
        n += got;
        pos += took;
    }
    out[n] = '\0';
    *used = pos;
    return rc;
}

static int test_chunked(int seed, int i) {
    static const char
        body[] = "5\r\nhello\r\n0006 \t;ext=\"a b\"\r\n world\r\n0;x\r\n"
                 "Trailer: value\r\nOther:\r\n\r\n";
    static const char *const bad[] = {
        "\r\n",
        "g\r\n",
        " 5\r\nhello\r\n",
        "0x5\r\nhello\r\n",
        "-5\r\nhello\r\n",
        "5\nhello\r\n",
        "5\r\rhello\r\n",
        "5 5\r\nhello\r\n",
        "5;a\nb\r\nhello\r\n",
        "5\r\nhello!\r\n",
        "5\r\nhello\n",
        "00000000000000005\r\nhello\r\n",
        "0\r\n\n",
        "0\r\n: x\r\n\r\n",
        "0\r\n folded\r\n\r\n",
        "0\r\nno colon\r\n\r\n",
        "0\r\nA: b\n\r\n",
        "0\r\n\rx",
    };
    const size_t n = sizeof(body) - 1;
    char in[sizeof(body) + 8], out[256], big[10000];
    size_t used;
    (void)seed, (void)i;

    /* What follows the body is left alone. */
    memcpy(in, body, n);
    memcpy(in + n, "GET /", 6);
    for (size_t step = 1; step <= n + 5; step++) {
        PF_ASSERT_ALWAYS_EQ(decode(in, n + 5, step, out, &used), 0);
        PF_ASSERT_ALWAYS_STR_EQ(out, "hello world");
        PF_ASSERT_ALWAYS_EQ(used, n);
    }
    PF_ASSERT_ALWAYS_EQ(decode(body, n - 1, n, out, &used), -1);
    PF_ASSERT_ALWAYS_EQ(decode("0\r\n\r\n", 5, 5, out, &used), 0);
    PF_ASSERT_ALWAYS_STR_EQ(out, "");

    for (size_t k = 0; k < sizeof(bad) / sizeof(*bad); k++) {
        for (size_t step = 1; step <= 64; step += 63) {
            int rc = decode(bad[k], strlen(bad[k]), step, out, &used);

            if (rc != 400) {
                fprintf(stderr, "# case %zu: %d\n", k, rc);
                PF_ASSERT_ALWAYS(!"accepted");
            }
        }
    }

    /* Extensions and trailers are bounded. */
    memset(big, 'x', sizeof(big));
    memcpy(big, "5;", 2);
    PF_ASSERT_ALWAYS_EQ(decode(big, 100, 100, out, &used), -1);
    PF_ASSERT_ALWAYS_EQ(decode(big, sizeof(big), 100, out, &used), 400);
    memcpy(big, "0\r\nx:", 5);
    PF_ASSERT_ALWAYS_EQ(decode(big, 8000, 100, out, &used), -1);
    PF_ASSERT_ALWAYS_EQ(decode(big, sizeof(big), 100, out, &used), 400);
    return PF_TEST_PASS;
}

const pf_test_t h1_tests[] = {
    { test_head, "head" },
    { test_malformed, "malformed" },
    { test_absolute, "absolute" },
    { test_framing, "framing" },
    { test_connection, "connection" },
    { test_limits, "limits" },
    { test_chunked, "chunked" },
    { 0 },
};
