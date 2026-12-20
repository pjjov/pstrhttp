/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Unit tests of the FastCGI parser. */

#include "proto/fcgi.h"
#include "tests.h"

#include <pstring/transform.h>
#include <string.h>

static int is(const pstring_t *s, const char *text) {
    return pstrlen(s) == strlen(text)
        && memcmp(pstrbuf(s), text, pstrlen(s)) == 0;
}

/* Appends a record with `padding` bytes of it. */
static size_t record(
    char *out, int type, unsigned id, const char *data, size_t n, int padding
) {
    pstrhttp__fcgi_header(out, type, id, n);
    out[6] = (char)padding;
    if (n)
        memcpy(out + 8, data, n);
    memset(out + 8 + n, 0x7F, (size_t)padding);
    return 8 + n + (size_t)padding;
}

static int test_records(int seed, int i) {
    static const char begin[8] = { 0, 1, 1 };
    char in[256], seen[256];
    size_t length = 0;
    (void)seed, (void)i;

    length += record(
        in + length, PSTRHTTP__FCGI_BEGIN_REQUEST, 258, begin, 8, 3
    );
    length += record(in + length, PSTRHTTP__FCGI_STDIN, 258, "hello", 5, 0);
    length += record(
        in + length, PSTRHTTP__FCGI_STDIN, 258, " you", 4, 255 % 7
    );
    length += record(in + length, PSTRHTTP__FCGI_STDIN, 258, NULL, 0, 1);
    length += record(in + length, 77, 0, "?", 1, 0);

    /* The same records however the input is split. */
    for (size_t chunk = 1; chunk <= length; chunk++) {
        struct pstrhttp__fcgi_reader r = { 0 };
        size_t pos = 0, have = 0, n = 0;
        int begins = 0, ends = 0, others = 0;

        for (;;) {
            const char *data;
            size_t used, got;
            int rc = pstrhttp__fcgi_next(
                &r, in + pos, have - pos, &used, &data, &got
            );

            PF_ASSERT_ALWAYS(used <= have - pos);
            pos += used;
            if (rc == PSTRHTTP__FCGI_MORE) {
                if (have == length)
                    break;
                have = length - have < chunk ? length : have + chunk;
                continue;
            }
            PF_ASSERT_ALWAYS_EQ(rc, PSTRHTTP__FCGI_RECORD);
            if (r.type == PSTRHTTP__FCGI_BEGIN_REQUEST) {
                PF_ASSERT_ALWAYS_EQ(r.id, 258);
                PF_ASSERT_ALWAYS_EQ(got, 8);
                PF_ASSERT_ALWAYS_EQ(memcmp(data, begin, 8), 0);
                begins++;
            } else if (r.type == PSTRHTTP__FCGI_STDIN) {
                memcpy(seen + n, data, got);
                n += got;
                ends += !got;
            } else {
                PF_ASSERT_ALWAYS_EQ(r.type, 77);
                PF_ASSERT_ALWAYS_EQ(r.id, 0);
                others++;
            }
        }
        PF_ASSERT_ALWAYS_EQ(pos, length);
        PF_ASSERT_ALWAYS(n == 9 && memcmp(seen, "hello you", 9) == 0);
        PF_ASSERT_ALWAYS(begins == 1 && ends == 1 && others == 1);
    }
    return PF_TEST_PASS;
}

static int test_broken_records(int seed, int i) {
    struct pstrhttp__fcgi_reader r = { 0 };
    const char *data;
    char in[16];
    size_t used, n;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__fcgi_next(&r, "GET / HTTP/1.1", 14, &used, &data, &n),
        PSTRHTTP__FCGI_BROKEN
    );
    /* Only streams may be long. */
    pstrhttp__fcgi_header(in, PSTRHTTP__FCGI_GET_VALUES, 0, 1025);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__fcgi_next(&r, in, 8, &used, &data, &n), PSTRHTTP__FCGI_BROKEN
    );
    pstrhttp__fcgi_header(in, PSTRHTTP__FCGI_STDIN, 1, 65535);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__fcgi_next(&r, in, 8, &used, &data, &n), PSTRHTTP__FCGI_MORE
    );
    PF_ASSERT_ALWAYS_EQ(used, 8);
    return PF_TEST_PASS;
}

static int test_pairs(int seed, int i) {
    /* Long and short lengths, then one that claims too much. */
    static const char in[] = "\x80\x00\x00\x01\x02"
                             "axy"
                             "\x01\x00"
                             "b"
                             "\x01\x80\x00\x00\x05"
                             "cd";
    static const char huge[] = "\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF"
                               "a";
    const char *p = in;
    size_t left = sizeof(in) - 1;
    pstring_t n, v;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(pstrhttp__fcgi_pair(&p, &left, &n, &v));
    PF_ASSERT_ALWAYS(is(&n, "a") && is(&v, "xy"));
    PF_ASSERT_ALWAYS(pstrhttp__fcgi_pair(&p, &left, &n, &v));
    PF_ASSERT_ALWAYS(is(&n, "b") && is(&v, ""));
    PF_ASSERT_ALWAYS(!pstrhttp__fcgi_pair(&p, &left, &n, &v));

    p = huge;
    left = sizeof(huge) - 1;
    PF_ASSERT_ALWAYS(!pstrhttp__fcgi_pair(&p, &left, &n, &v));
    left = 3;
    PF_ASSERT_ALWAYS(!pstrhttp__fcgi_pair(&p, &left, &n, &v));
    left = 0;
    PF_ASSERT_ALWAYS(!pstrhttp__fcgi_pair(&p, &left, &n, &v));
    return PF_TEST_PASS;
}

static struct pstrhttp__fcgi_request req;
static char params[4096], text[PSTRHTTP__FCGI_TEXT(4096)];

/* Parses variables given as names and values, ended by NULL. */
static int parse(const char *const *vars) {
    size_t n = 0;

    for (; *vars; vars += 2)
        n += pstrhttp__fcgi_put(params + n, vars[0], vars[1]);
    return pstrhttp__fcgi_parse(&req, params, n, text);
}

#define PARSE(...) parse((const char *const[]) { __VA_ARGS__, NULL })

static const pstring_t *header(const char *name) {
    for (size_t i = 0; i < req.count; i++) {
        if (is(&req.names[i], name))
            return &req.values[i];
    }
    return NULL;
}

static int test_variables(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(
        PARSE(
            "REQUEST_METHOD",
            "POST",
            "REQUEST_URI",
            "/a%20b?x=1",
            "SCRIPT_NAME",
            "/ignored",
            "CONTENT_TYPE",
            "text/plain",
            "CONTENT_LENGTH",
            "12",
            "REMOTE_ADDR",
            "10.0.0.7",
            "HTTPS",
            "on",
            "HTTP_HOST",
            "example.org",
            "HTTP_ACCEPT_LANGUAGE",
            "sr",
            /* As nginx sends them: next to the real ones. */
            "HTTP_CONTENT_LENGTH",
            "99",
            "HTTP_CONTENT_TYPE",
            "x/y",
            "HTTP_TRANSFER_ENCODING",
            "chunked",
            "HTTP_X_EMPTY",
            ""
        ),
        0
    );
    PF_ASSERT_ALWAYS(is(&req.method, "POST"));
    PF_ASSERT_ALWAYS(is(&req.target, "/a%20b?x=1"));
    PF_ASSERT_ALWAYS(is(&req.remoteAddr, "10.0.0.7"));
    PF_ASSERT_ALWAYS(req.secure && req.hasLength && !req.unsized);
    PF_ASSERT_ALWAYS_EQ(req.length, 12);
    PF_ASSERT_ALWAYS_EQ(req.count, 5);
    PF_ASSERT_ALWAYS(is(header("Host"), "example.org"));
    PF_ASSERT_ALWAYS(is(header("Accept-Language"), "sr"));
    PF_ASSERT_ALWAYS(is(header("X-Empty"), ""));
    PF_ASSERT_ALWAYS(is(header("Content-Type"), "text/plain"));
    PF_ASSERT_ALWAYS(is(header("Content-Length"), "12"));

    /* Nothing is kept from the last one; empty variables don't count. */
    PF_ASSERT_ALWAYS_EQ(
        PARSE(
            "REQUEST_METHOD",
            "GET",
            "REQUEST_URI",
            "/",
            "CONTENT_TYPE",
            "",
            "CONTENT_LENGTH",
            "",
            "HTTPS",
            "off"
        ),
        0
    );
    PF_ASSERT_ALWAYS(!req.secure && !req.hasLength && !req.unsized);
    PF_ASSERT_ALWAYS_EQ(req.count, 0);

    /* A body without a length. */
    PF_ASSERT_ALWAYS_EQ(
        PARSE(
            "REQUEST_METHOD",
            "POST",
            "REQUEST_URI",
            "/",
            "CONTENT_LENGTH",
            "",
            "REQUEST_SCHEME",
            "https",
            "HTTP_TRANSFER_ENCODING",
            "chunked"
        ),
        0
    );
    PF_ASSERT_ALWAYS(req.unsized && req.secure);
    PF_ASSERT_ALWAYS(is(header("Transfer-Encoding"), "chunked"));
    return PF_TEST_PASS;
}

static int test_target(int seed, int i) {
    (void)seed, (void)i;

    /* Plain CGI has decoded paths only. */
    PF_ASSERT_ALWAYS_EQ(
        PARSE(
            "REQUEST_METHOD",
            "GET",
            "SCRIPT_NAME",
            "/app",
            "PATH_INFO",
            "/50% \xC5\xA1?",
            "QUERY_STRING",
            "a=%20"
        ),
        0
    );
    PF_ASSERT_ALWAYS(is(&req.target, "/app/50%25%20%C5%A1%3F?a=%20"));
    PF_ASSERT_ALWAYS_EQ(PARSE("REQUEST_METHOD", "GET"), 0);
    PF_ASSERT_ALWAYS(is(&req.target, "/"));
    return PF_TEST_PASS;
}

static int test_malformed(int seed, int i) {
    size_t n;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(PARSE("REQUEST_URI", "/"), 400);
    PF_ASSERT_ALWAYS_EQ(PARSE("REQUEST_METHOD", "G T"), 400);
    PF_ASSERT_ALWAYS_EQ(
        PARSE("REQUEST_METHOD", "GET", "REQUEST_URI", "/\r\n"), 400
    );
    PF_ASSERT_ALWAYS_EQ(
        PARSE("REQUEST_METHOD", "GET", "CONTENT_LENGTH", "-1"), 400
    );
    PF_ASSERT_ALWAYS_EQ(
        PARSE(
            "REQUEST_METHOD", "GET", "CONTENT_LENGTH", "18446744073709551616"
        ),
        400
    );
    PF_ASSERT_ALWAYS_EQ(
        PARSE("REQUEST_METHOD", "GET", "HTTP_X", "a\nb: c"), 400
    );
    PF_ASSERT_ALWAYS_EQ(PARSE("REQUEST_METHOD", "GET", "HTTP_X: Y", "z"), 400);
    PF_ASSERT_ALWAYS_EQ(PARSE("REQUEST_METHOD", "GET", "HTTP_", "z"), 400);

    /* Cut off in the middle. */
    n = pstrhttp__fcgi_put(params, "REQUEST_METHOD", "GET");
    PF_ASSERT_ALWAYS_EQ(pstrhttp__fcgi_parse(&req, params, n - 1, text), 400);

    for (int k = 0; k <= PSTRHTTP__FCGI_HEADERS_MAX; k++)
        n += pstrhttp__fcgi_put(params + n, "HTTP_A", "b");
    PF_ASSERT_ALWAYS_EQ(pstrhttp__fcgi_parse(&req, params, n, text), 431);
    return PF_TEST_PASS;
}

const pf_test_t fcgi_tests[] = {
    { test_records, "records" },
    { test_broken_records, "broken_records" },
    { test_pairs, "pairs" },
    { test_variables, "variables" },
    { test_target, "target" },
    { test_malformed, "malformed" },
    { 0 },
};
