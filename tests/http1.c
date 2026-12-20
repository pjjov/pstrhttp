/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in HTTP/1.1 backend: what the tests shared with other backends
    (server.c) don't cover. */

#include "client.h"
#include "tests.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <cpolyfill/threads.h>
#include <errno.h>
#include <pstring/format.h>
#include <pstring/http.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

static PF_ATOMIC(pstrhttp_ctx_t *) parked;
static PF_ATOMIC(pstrhttp_stream_t *) streaming;
static PF_ATOMIC(int) notified;

static pstrhttp_ctx_t *wait_parked(void) {
    for (int i = 0; i < 5000; i++) {
        pstrhttp_ctx_t *ctx = PF_ATOMIC_EXCHANGE(&parked, NULL);
        if (ctx)
            return ctx;
        sleep_ms(1);
    }
    return NULL;
}

static pstrhttp_stream_t *wait_stream(void) {
    for (int i = 0; i < 5000; i++) {
        pstrhttp_stream_t *s = PF_ATOMIC_EXCHANGE(&streaming, NULL);
        if (s)
            return s;
        sleep_ms(1);
    }
    return NULL;
}

static int hello(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "hello", 5);
}

static int echo(pstrhttp_ctx_t *ctx) {
    const pstring_t *body = pstrhttp_body(ctx);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(body), pstrlen(body));
}

static int param(pstrhttp_ctx_t *ctx) {
    const pstring_t *id = pstrhttp_param(ctx, "id");
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(id), pstrlen(id));
}

static int host(pstrhttp_ctx_t *ctx) {
    const pstring_t *h = pstrhttp_header(ctx, "Host", 0);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(h), pstrlen(h));
}

static int bye(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Connection", "x-option, Close");
    return pstrhttp_send(ctx, 200, NULL, "bye", 3);
}

static int slow(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    PF_ATOMIC_STORE(&parked, ctx);
    return rc;
}

static int deny(pstrhttp_ctx_t *ctx) { return pstrhttp_throw(ctx, 403, "no"); }

static void on_notify(pstrhttp_stream_t *s, void *user) {
    (void)s, (void)user;
    PF_ATOMIC_FETCH_ADD(&notified, 1);
}

static int stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    pstrhttp_stream_notify(s, on_notify, NULL);
    PF_ATOMIC_STORE(&streaming, s);
    return PSTRHTTP_END;
}

static char pattern(size_t k) { return (char)('a' + (k * 7 + k / 13) % 26); }

#define BIG ((size_t)5 << 20)

static int big(pstrhttp_ctx_t *ctx) {
    pstring_t *out = pstrhttp_res_body(ctx);
    char chunk[4096];

    for (size_t k = 0; k < BIG; k += sizeof(chunk)) {
        for (size_t j = 0; j < sizeof(chunk); j++)
            chunk[j] = pattern(k + j);
        if (pstrcatb(out, chunk, sizeof(chunk)))
            return -ENOMEM;
    }
    pstrhttp_status(ctx, 200);
    return PSTRHTTP_END;
}

static char file_path[600];

static int file(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send_file(ctx, file_path, 0);
}

static int init_app(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *guarded;
    (void)user;

    pstrhttp_body_limit(root, (size_t)8 << 20);
    pstrhttp_route(root, PSTRHTTP_GET, "/hello", hello);
    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_route(root, PSTRHTTP_GET, "/id/:id", param);
    pstrhttp_route(root, PSTRHTTP_GET, "/host", host);
    pstrhttp_route(root, PSTRHTTP_GET, "/bye", bye);
    pstrhttp_route(root, PSTRHTTP_GET, "/slow", slow);
    pstrhttp_route(root, PSTRHTTP_GET, "/stream", stream);
    pstrhttp_route(root, PSTRHTTP_GET, "/big", big);
    pstrhttp_route(root, PSTRHTTP_GET, "/file", file);

    guarded = pstrhttp_group(root, "/guarded");
    pstrhttp_use(guarded, PSTRHTTP_PHASE_BEFORE, deny);
    pstrhttp_route(guarded, PSTRHTTP_POST, "/echo", echo);
    return 0;
}

static struct pstrhttp_opt options(void) {
    struct pstrhttp_opt opt = { 0 };

    opt.backend = PSTRHTTP_BACKEND_HTTP1;
    opt.address = "127.0.0.1";
    opt.init = init_app;
    return opt;
}

static pstrhttp_t *start(const struct pstrhttp_opt *opt, int *port) {
    pstrhttp_t *srv = pstrhttp_open(opt);

    if (!srv)
        return NULL;
    if (pstrhttp_start(srv)) {
        pstrhttp_close(srv);
        return NULL;
    }
    *port = pstrhttp_port(srv);
    return srv;
}

/* ------------------------------------------------------------------------ */
/* Client                                                                   */
/* ------------------------------------------------------------------------ */

#define GET(path) "GET " path " HTTP/1.1\r\nHost: x\r\n\r\n"

/* The next response has this status and body. */
static bool expect(struct client *c, int status, const char *body) {
    struct reply r;

    if (client_read(c, &r, false)) {
        pf_test_log("no response, expected %d", status);
        return false;
    }
    if (r.status != status || strcmp(r.body, body) != 0) {
        pf_test_log("%d %s, expected %d %s", r.status, r.body, status, body);
        return false;
    }
    return true;
}

/* The server closed the connection, and sent nothing more. */
static bool closed(struct client *c) {
    return c->len == 0 && client_fill(c) <= 0 && c->len == 0;
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static int test_pipelining(int seed, int i) {
    struct pstrhttp_opt opt = options();
    pstrhttp_ctx_t *ctx;
    struct client c;
    pstrhttp_t *srv;
    char id[16];
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    /* Bodies in between, and one request without an answer yet. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            GET("/id/1") "POST /echo HTTP/1.1\r\nHost: x\r\n"
                         "Content-Length: 3\r\n\r\ntwo"
                         "POST /echo HTTP/1.1\r\nHost: x\r\n"
                         "Transfer-Encoding: chunked\r\n\r\n"
                         "5\r\nthree\r\n0\r\n\r\n" GET("/slow") GET("/id/5")
        ),
        0
    );
    PF_ASSERT_ALWAYS(expect(&c, 200, "1"));
    PF_ASSERT_ALWAYS(expect(&c, 200, "two"));
    PF_ASSERT_ALWAYS(expect(&c, 200, "three"));
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    /* Arrives while the connection is parked. */
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/id/6")), 0);
    sleep_ms(20);
    PF_ASSERT_ALWAYS_EQ(c.len, 0);
    pstrhttp_resume(ctx, pstrhttp_send(ctx, 200, NULL, "4", 1));
    PF_ASSERT_ALWAYS(expect(&c, 200, "4"));
    PF_ASSERT_ALWAYS(expect(&c, 200, "5"));
    PF_ASSERT_ALWAYS(expect(&c, 200, "6"));

    /* More than any buffer holds, while nobody reads. */
    for (int k = 0; k < 2000; k++) {
        char request[64];
        snprintf(
            request,
            sizeof(request),
            "GET /id/%d HTTP/1.1\r\nHost: x\r\n\r\n",
            k
        );
        PF_ASSERT_ALWAYS_EQ(client_send(&c, request), 0);
    }
    for (int k = 0; k < 2000; k++) {
        snprintf(id, sizeof(id), "%d", k);
        PF_ASSERT_ALWAYS(expect(&c, 200, id));
    }

    /* Nothing after a response that closes. */
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/bye") GET("/hello")), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "bye"));
    PF_ASSERT_ALWAYS(closed(&c));

    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_split(int seed, int i) {
    static const char text[] = "\r\nPOST /echo HTTP/1.1\r\nHost: x\r\n"
                               "Transfer-Encoding: chunked\r\n\r\n"
                               "3;a=b\r\nabc\r\n2\r\nde\r\n0\r\nT: x\r\n\r\n";
    struct pstrhttp_opt opt = options();
    struct client c;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    pf_socket_set_nodelay(c.s, true);
    for (size_t k = 0; k < sizeof(text) - 1; k++) {
        char byte[2] = { text[k], '\0' };
        PF_ASSERT_ALWAYS_EQ(client_send(&c, byte), 0);
        if (k % 8 == 0)
            sleep_ms(1);
    }
    PF_ASSERT_ALWAYS(expect(&c, 200, "abcde"));
    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_refused(int seed, int i) {
    static const struct {
        int status;
        const char *text;
    } cases[] = {
        { 400, "nonsense\r\n\r\n" },
        { 400, "GET /hello HTTP/1.1\r\n\r\n" },
        { 505, "GET /hello HTTP/3.0\r\nHost: x\r\n\r\n" },
        { 417, "GET /hello HTTP/1.1\r\nHost: x\r\nExpect: x\r\n\r\n" },
        { 501,
          "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n" },
        { 400,
          "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n"
          "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n" },
        { 400,
          "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
          "\r\n3\r\nabcd\r\n0\r\n\r\n" },
    };
    struct pstrhttp_opt opt = options();
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    char large[1200];
    int port;
    (void)seed, (void)i;

    opt.limits.maxHeaders = 512;
    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* The error, then the end: what follows can't be trusted. */
    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
        PF_ASSERT_ALWAYS_EQ(client_send(&c, cases[k].text), 0);
        PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/hello")), 0);
        PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
        if (r.status != cases[k].status)
            pf_test_log("case %zu: %d", k, r.status);
        PF_ASSERT_ALWAYS_EQ(r.status, cases[k].status);
        PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "close");
        PF_ASSERT_ALWAYS(closed(&c));
        client_close(&c);
    }

    memset(large, 'a', sizeof(large) - 1);
    large[sizeof(large) - 1] = '\0';
    memcpy(large, "GET /", 5);
    PF_ASSERT_ALWAYS_EQ(fetch(port, large, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 414);
    memcpy(large, "GET / HTTP/1.1\r\nA: ", 19);
    PF_ASSERT_ALWAYS_EQ(fetch(port, large, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 431);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_semantics(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* HTTP/1.1 stays open and says the date. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/hello")), 0);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_NULL(reply_header(&r, "Connection"));
    PF_ASSERT_ALWAYS_EQ(strlen(reply_header(&r, "Date")), 29);

    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET http://real:1/host HTTP/1.1\r\nHost: fake\r\n\r\n"
        ),
        0
    );
    PF_ASSERT_ALWAYS(expect(&c, 200, "real:1"));

    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "close");
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    /* HTTP/1.0 only stays open if asked. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "keep-alive");
    PF_ASSERT_ALWAYS_EQ(client_send(&c, "GET /hello HTTP/1.0\r\n\r\n"), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "hello"));
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    /* A client that is done sending still gets its answer. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/hello") GET("/host")), 0);
    PF_ASSERT_ALWAYS_EQ(pf_shutdown(c.s, PF_SHUT_WR), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "hello"));
    PF_ASSERT_ALWAYS(expect(&c, 200, "x"));
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_stream_old(int seed, int i) {
    struct pstrhttp_opt opt = options();
    pstrhttp_stream_t *s;
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    /* HTTP/1.0 has no chunks: the stream ends with the connection. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET /stream HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"
        ),
        0
    );
    s = wait_stream();
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "one ", 4), 0);
    sleep_ms(20);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "two", 3), 0);
    pstrhttp_stream_end(s);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "one two");
    PF_ASSERT_ALWAYS_NULL(reply_header(&r, "Transfer-Encoding"));
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "close");
    client_close(&c);

    /* HEAD of a stream: the head, and the connection goes on. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "HEAD /stream HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    s = wait_stream();
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, true), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    pstrhttp_stream_end(s);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/hello")), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "hello"));
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

#define EXPECT_POST(path, length)                                  \
    "POST " path " HTTP/1.1\r\nHost: x\r\nContent-Length: " length \
    "\r\nExpect: 100-continue\r\n\r\n"

static int test_continue(int seed, int i) {
    static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
    struct pstrhttp_opt opt = options();
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* The body only comes after the interim response. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, EXPECT_POST("/echo", "4")), 0);
    while (c.len < sizeof(interim) - 1)
        PF_ASSERT_ALWAYS_EQ(client_fill(&c), 1);
    PF_ASSERT_ALWAYS_EQ(c.len, sizeof(interim) - 1);
    PF_ASSERT_ALWAYS_EQ(memcmp(c.buf, interim, c.len), 0);
    consume(&c, c.len);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, "body"), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "body"));

    /* Not needed if the body is there already. */
    PF_ASSERT_ALWAYS_EQ(client_send(&c, EXPECT_POST("/echo", "4") "BODY"), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "BODY"));

    /* Refused without asking for the body: whether one follows is
       unknown, so the connection ends. */
    PF_ASSERT_ALWAYS_EQ(client_send(&c, EXPECT_POST("/guarded/echo", "4")), 0);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 403);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "close");
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_unread_body(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    pstring_t body = { 0 };
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* A small one is dropped, either framing. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /guarded/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 6\r\n"
            "\r\nGET /h"
        ),
        0
    );
    PF_ASSERT_ALWAYS(expect(&c, 403, "no"));
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /guarded/echo HTTP/1.1\r\nHost: x\r\n"
            "Transfer-Encoding: chunked\r\n\r\n5\r\nhel"
        ),
        0
    );
    PF_ASSERT_ALWAYS(expect(&c, 403, "no"));
    PF_ASSERT_ALWAYS_EQ(client_send(&c, "lo\r\n0\r\n\r\n" GET("/hello")), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "hello"));
    client_close(&c);

    /* A large one ends the connection, and the response still arrives
       although the client is sending. */
    PF_ASSERT_ALWAYS_EQ(pstralloc(&body, 1 << 20, NULL), 0);
    for (int k = 0; k < 1000; k++)
        PF_ASSERT_ALWAYS_EQ(pstrcats(&body, "0123456789", 0), 0);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /guarded/echo HTTP/1.1\r\nHost: x\r\n"
            "Content-Length: 1000000\r\n\r\n"
        ),
        0
    );
    for (int k = 0; k < 20; k++) {
        PF_ASSERT_ALWAYS(pf_send(c.s, pstrbuf(&body), pstrlen(&body), 0) > 0);
        sleep_ms(1);
    }
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 403);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Connection"), "close");
    client_close(&c);

    pstrfree(&body);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

/* Receives `length` bytes of the pattern behind a response head. */
static bool receive_pattern(struct client *c, size_t length, bool slowly) {
    const char *end;
    size_t pos = 0;

    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return false;
    }
    if (strncmp(c->buf, "HTTP/1.1 20", 11) != 0 /* 200 or 206 */)
        return false;
    consume(c, (size_t)(end - c->buf) + 4);

    for (;;) {
        for (size_t k = 0; k < c->len; k++) {
            if (c->buf[k] != pattern(pos + k))
                return false;
        }
        pos += c->len;
        c->len = 0;
        if (pos >= length)
            return pos == length;
        if (slowly && pos < (1 << 20))
            sleep_ms(1);
        if (client_fill(c) <= 0)
            return false;
    }
}

static int send_pattern(void *arg) {
    struct client *c = arg;
    char chunk[1000];

    for (size_t k = 0; k < BIG; k += sizeof(chunk)) {
        size_t n = BIG - k < sizeof(chunk) ? BIG - k : sizeof(chunk), sent = 0;

        for (size_t j = 0; j < n; j++)
            chunk[j] = pattern(k + j);
        while (sent < n) {
            pf_ssize_t rc = pf_send(c->s, chunk + sent, n - sent, 0);
            if (rc <= 0)
                return -1;
            sent += (size_t)rc;
        }
    }
    return 0;
}

/* Bodies much larger than the buffers, from memory, a file, and echoed. */
static int test_big(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client c;
    pf_thrd_t thread;
    pstrhttp_t *srv;
    pstring_t text = { 0 };
    char dir[512], head[128];
    int port, sent = -1;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_tempdir(dir, sizeof(dir)), 0);
    snprintf(file_path, sizeof(file_path), "%s/big", dir);
    PF_ASSERT_ALWAYS_EQ(pstralloc(&text, BIG, NULL), 0);
    for (size_t k = 0; k < BIG; k++) {
        char byte = pattern(k);
        PF_ASSERT_ALWAYS_EQ(pstrcatb(&text, &byte, 1), 0);
    }
    PF_ASSERT_ALWAYS_EQ(pf_write_file(file_path, pstrbuf(&text), BIG, 0), 0);
    pstrfree(&text);

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/big")), 0);
    PF_ASSERT_ALWAYS(receive_pattern(&c, BIG, true));
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/file")), 0);
    PF_ASSERT_ALWAYS(receive_pattern(&c, BIG, true));

    /* A part larger than a buffer, not ending with the file. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET /file HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99999\r\n\r\n"
        ),
        0
    );
    PF_ASSERT_ALWAYS(receive_pattern(&c, 100000, true));

    snprintf(
        head,
        sizeof(head),
        "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n",
        BIG
    );
    PF_ASSERT_ALWAYS_EQ(client_send(&c, head), 0);
    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, send_pattern, &c), pf_thrd_success
    );
    PF_ASSERT_ALWAYS(receive_pattern(&c, BIG, false));
    pf_thrd_join(thread, &sent);
    PF_ASSERT_ALWAYS_EQ(sent, 0);

    /* Leaving in the middle of a response. */
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/big")), 0);
    PF_ASSERT_ALWAYS_EQ(client_fill(&c), 1);
    client_close(&c);

    pstrhttp_close(srv);
    pf_unlink(file_path);
    pf_rmdir(dir);
    return PF_TEST_PASS;
}

/* A file that got shorter since its headers were made: the connection
   closes early, which tells the client. */
static int test_file_shrinks(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client c;
    pstrhttp_t *srv;
    pstring_t text = { 0 };
    char dir[512];
    size_t total = 0;
    int port, rc;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_tempdir(dir, sizeof(dir)), 0);
    snprintf(file_path, sizeof(file_path), "%s/shrinks", dir);
    PF_ASSERT_ALWAYS_EQ(pstralloc(&text, BIG * 4, NULL), 0);
    for (size_t k = 0; k < BIG * 4; k += 16)
        PF_ASSERT_ALWAYS_EQ(pstrcatb(&text, "0123456789abcdef", 16), 0);
    PF_ASSERT_ALWAYS_EQ(
        pf_write_file(file_path, pstrbuf(&text), BIG * 4, 0), 0
    );
    pstrfree(&text);

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/file")), 0);
    PF_ASSERT_ALWAYS_EQ(client_fill(&c), 1);

    /* The socket buffers hold less than the file, so it is being sent. */
    PF_ASSERT_ALWAYS_EQ(pf_truncate(file_path, 10), 0);
    do {
        total += c.len;
        c.len = 0;
    } while ((rc = client_fill(&c)) == 1);
    PF_ASSERT_ALWAYS_EQ(rc, 0);
    PF_ASSERT_ALWAYS(total < BIG * 4);

    client_close(&c);
    pstrhttp_close(srv);
    pf_unlink(file_path);
    pf_rmdir(dir);
    return PF_TEST_PASS;
}

static int test_timeouts(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client c;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    opt.limits.headerTimeoutMs = 150;
    opt.limits.bodyTimeoutMs = 150;
    opt.limits.idleTimeoutMs = 150;
    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* No request at all: nothing to answer. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    /* A head that trickles in doesn't extend the time it has. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, "GET /hello HTTP/1.1\r\n"), 0);
    for (int k = 0; k < 40; k++) {
        if (client_send(&c, "a"))
            break;
        sleep_ms(10);
    }
    PF_ASSERT_ALWAYS(expect(&c, 408, "Request Timeout"));
    client_close(&c);

    /* Idle after a response. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/hello")), 0);
    PF_ASSERT_ALWAYS(expect(&c, 200, "hello"));
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    /* A body may take longer in total, not between two pieces. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n"
        ),
        0
    );
    for (int k = 0; k < 4; k++) {
        sleep_ms(50);
        PF_ASSERT_ALWAYS_EQ(client_send(&c, "x"), 0);
    }
    PF_ASSERT_ALWAYS(expect(&c, 408, "Request Timeout"));
    PF_ASSERT_ALWAYS(closed(&c));
    client_close(&c);

    /* Suspended exchanges have no timeout. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/slow")), 0);
    {
        pstrhttp_ctx_t *ctx = wait_parked();
        PF_ASSERT_ALWAYS_NOT_NULL(ctx);
        sleep_ms(300);
        pstrhttp_resume(ctx, pstrhttp_send(ctx, 200, NULL, "late", 4));
    }
    PF_ASSERT_ALWAYS(expect(&c, 200, "late"));
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_limits(int seed, int i) {
    struct pstrhttp_opt opt = options();
    struct client a, b, c;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    /* The third connection waits for one of the others to end, which is
       on another loop. */
    opt.limits.maxConnections = 2;
    opt.ioThreads = 3;
    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&a, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&a, GET("/id/a")), 0);
    PF_ASSERT_ALWAYS(expect(&a, 200, "a"));
    PF_ASSERT_ALWAYS_EQ(client_open(&b, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&b, GET("/id/b")), 0);
    PF_ASSERT_ALWAYS(expect(&b, 200, "b"));
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/id/c")), 0);
    pf_socket_set_recv_timeout(c.s, 100);
    PF_ASSERT_ALWAYS_EQ(client_fill(&c), -1);
    pf_socket_set_recv_timeout(c.s, 5000);
    client_close(&b);
    PF_ASSERT_ALWAYS(expect(&c, 200, "c"));
    client_close(&a);
    client_close(&c);
    pstrhttp_close(srv);

    /* Per address: closed at once, until there is room again. */
    opt.limits.maxConnections = 0;
    opt.limits.maxPerAddress = 1;
    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&a, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&a, GET("/hello")), 0);
    PF_ASSERT_ALWAYS(expect(&a, 200, "hello"));
    PF_ASSERT_ALWAYS_EQ(client_open(&b, port), 0);
    PF_ASSERT_ALWAYS(closed(&b));
    client_close(&b);
    client_close(&a);
    for (int k = 0;; k++) {
        struct reply r;

        if (fetch(port, GET("/hello"), &r) == 0)
            break;
        PF_ASSERT_ALWAYS(k < 500);
        sleep_ms(10);
    }
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

/* A client that leaves is noticed while nothing is being sent. */
static int test_disconnect(int seed, int i) {
    struct pstrhttp_opt opt = options();
    pstrhttp_stream_t *s;
    pstrhttp_ctx_t *ctx;
    struct client c;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;

    srv = start(&opt, &port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/slow")), 0);
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 0);
    client_close(&c);
    for (int k = 0; k < 500 && !pstrhttp_aborted(ctx); k++)
        sleep_ms(10);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 1);
    sleep_ms(10);
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);

    PF_ATOMIC_STORE(&notified, 0);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(client_send(&c, GET("/stream")), 0);
    s = wait_stream();
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    client_close(&c);
    for (int k = 0; k < 500 && !PF_ATOMIC_LOAD(&notified); k++)
        sleep_ms(10);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&notified), 1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "x", 1), EPIPE);
    pstrhttp_stream_end(s);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Load                                                                     */
/* ------------------------------------------------------------------------ */

#define LOAD_CLIENTS 8
#define LOAD_ROUNDS 150

struct load {
    int port, id;
    PF_ATOMIC(int) * stop; /** Errors are fine once it is set */
};

/* Keep-alive, pipelined and one-shot requests, with bodies. */
static int load_client(void *arg) {
    struct load *l = arg;
    struct client c;
    int rc = -1;

    if (client_open(&c, l->port))
        return PF_ATOMIC_LOAD(l->stop) ? 0 : -1;
    for (int k = 0; k < LOAD_ROUNDS; k++) {
        char text[256], id[32];
        struct reply r;

        snprintf(id, sizeof(id), "%d-%d", l->id, k);
        snprintf(
            text,
            sizeof(text),
            "GET /id/%s HTTP/1.1\r\nHost: x\r\n\r\n"
            "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n%s",
            id,
            strlen(id),
            id
        );
        if (client_send(&c, text))
            goto done;
        for (int j = 0; j < 2; j++) {
            if (client_read(&c, &r, false))
                goto done;
            if (r.status != 200 || strcmp(r.body, id) != 0) {
                pf_test_log("%d %s, expected %s", r.status, r.body, id);
                client_close(&c);
                return -1;
            }
        }
        if (k % 10 == 9) {
            client_close(&c);
            if (client_open(&c, l->port))
                return PF_ATOMIC_LOAD(l->stop) ? 0 : -1;
        }
    }
    rc = 0;

done:
    client_close(&c);
    return PF_ATOMIC_LOAD(l->stop) ? 0 : rc;
}

/* Runs the clients; stops the server under them after `stopMs`, if any.
   Returns the number of clients that failed. */
static int load(unsigned ioThreads, unsigned workers, long stopMs) {
    struct pstrhttp_opt opt = options();
    pf_thrd_t threads[LOAD_CLIENTS];
    struct load args[LOAD_CLIENTS];
    PF_ATOMIC(int) stop;
    pstrhttp_t *srv;
    int port, failed = 0;

    opt.ioThreads = ioThreads;
    opt.workers = workers;
    PF_ATOMIC_STORE(&stop, 0);
    srv = start(&opt, &port);
    if (!srv)
        return -1;

    for (int k = 0; k < LOAD_CLIENTS; k++) {
        args[k] = (struct load) { port, k, &stop };
        if (pf_thrd_create(&threads[k], load_client, &args[k])
            != pf_thrd_success)
            return -1;
    }
    if (stopMs) {
        sleep_ms(stopMs);
        PF_ATOMIC_STORE(&stop, 1);
        pstrhttp_stop(srv, 1000);
        pstrhttp_close(srv);
    }
    for (int k = 0; k < LOAD_CLIENTS; k++) {
        int rc = -1;

        pf_thrd_join(threads[k], &rc);
        failed += rc != 0;
    }
    if (!stopMs)
        pstrhttp_close(srv);
    return failed;
}

static int test_load(int seed, int i) {
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_EQ(load(1, 0, 0), 0);
    PF_ASSERT_ALWAYS_EQ(load(3, 0, 0), 0);
    PF_ASSERT_ALWAYS_EQ(load(3, 3, 0), 0);
    return PF_TEST_PASS;
}

static int test_load_stop(int seed, int i) {
    (void)seed, (void)i;
    for (int k = 0; k < 5; k++) {
        PF_ASSERT_ALWAYS_EQ(load(3, 0, 10 + k), 0);
        PF_ASSERT_ALWAYS_EQ(load(3, 2, 10 + k), 0);
    }
    return PF_TEST_PASS;
}

const pf_test_t http1_only_tests[] = {
    { test_pipelining, "pipelining" },
    { test_split, "split" },
    { test_refused, "refused" },
    { test_semantics, "semantics" },
    { test_stream_old, "stream_old" },
    { test_continue, "continue" },
    { test_unread_body, "unread_body" },
    { test_big, "big" },
    { test_file_shrinks, "file_shrinks" },
    { test_timeouts, "timeouts" },
    { test_limits, "limits" },
    { test_disconnect, "disconnect" },
    { test_load, "load" },
    { test_load_stop, "load_stop" },
    { 0 },
};
