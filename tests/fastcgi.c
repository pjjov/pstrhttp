/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI backend, record by record: what the shared tests in server.c
    can't see through the gateway. */

#include "client.h"
#include "proto/fcgi.h"
#include "tests.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/stdlib.h>
#include <errno.h>
#include <pstring/http.h>
#include <pstring/http/fastcgi.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

#define BIG ((size_t)300000)

static PF_ATOMIC(pstrhttp_ctx_t *) parked;
static PF_ATOMIC(pstrhttp_stream_t *) streaming;

static char pattern(size_t k) { return (char)('a' + (k * 7 + k / 13) % 26); }

static int hello(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Connection", "close"); /* Left out */
    return pstrhttp_send(ctx, 200, NULL, "hello", 5);
}

static int echo(pstrhttp_ctx_t *ctx) {
    const pstring_t *body = pstrhttp_body(ctx);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(body), pstrlen(body));
}

static int big(pstrhttp_ctx_t *ctx) {
    pstring_t *out = pstrhttp_res_body(ctx);

    for (size_t k = 0; k < BIG; k++) {
        char c = pattern(k);
        if (pstrcatb(out, &c, 1))
            return -ENOMEM;
    }
    pstrhttp_status(ctx, 200);
    return PSTRHTTP_END;
}

static int info(pstrhttp_ctx_t *ctx) {
    const pstring_t *root = pstrhttp_fastcgi_param(ctx, "DOCUMENT_ROOT");
    const pstring_t *addr = pstrhttp_remote_addr(ctx);
    char text[256];
    int n;

    if (pstrhttp_fastcgi_param(ctx, "document_root")
        || pstrhttp_fastcgi_param(ctx, NULL))
        return -EINVAL;
    n = snprintf(
        text,
        sizeof(text),
        "%.*s|%.*s|%d",
        root ? (int)pstrlen(root) : 1,
        root ? pstrbuf(root) : "-",
        (int)pstrlen(addr),
        pstrbuf(addr),
        pstrhttp_is_secure(ctx)
    );
    return pstrhttp_send(ctx, 200, NULL, text, (size_t)n);
}

static int slow(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    PF_ATOMIC_STORE(&parked, ctx);
    return rc;
}

static int stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    PF_ATOMIC_STORE(&streaming, s);
    return PSTRHTTP_END;
}

static int init_app(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/hello", hello);
    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_route(root, PSTRHTTP_GET, "/big", big);
    pstrhttp_route(root, PSTRHTTP_GET, "/info", info);
    pstrhttp_route(root, PSTRHTTP_GET | PSTRHTTP_POST, "/slow", slow);
    pstrhttp_route(root, PSTRHTTP_GET, "/stream", stream);
    return 0;
}

static void base_options(struct pstrhttp_opt *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->backend = PSTRHTTP_BACKEND_FASTCGI;
    opt->address = "127.0.0.1";
    opt->init = init_app;
}

static pstrhttp_t *start(const struct pstrhttp_opt *opt) {
    pstrhttp_t *srv = pstrhttp_open(opt);

    if (srv && pstrhttp_start(srv)) {
        pstrhttp_close(srv);
        return NULL;
    }
    return srv;
}

static pstrhttp_t *start_app(void) {
    struct pstrhttp_opt opt;

    base_options(&opt);
    return start(&opt);
}

/* Takes what a handler left in `slot`. */
#define WAIT_FOR(slot, out)                                  \
    do {                                                     \
        for (int k = 0; k < 5000; k++) {                     \
            if (((out) = PF_ATOMIC_EXCHANGE(&(slot), NULL))) \
                break;                                       \
            sleep_ms(1);                                     \
        }                                                    \
    } while (0)

/* ------------------------------------------------------------------------ */
/* Web server side                                                          */
/* ------------------------------------------------------------------------ */

/* Records to send, built in one buffer. */
static char out[1 << 20];
static size_t outLength;

static void add(int type, unsigned id, const char *data, size_t n) {
    pstrhttp__fcgi_header(out + outLength, type, id, n);
    if (n)
        memcpy(out + outLength + 8, data, n);
    outLength += 8 + n;
}

static void add_begin(unsigned id, int role, int flags) {
    char body[8] = { 0, (char)role, (char)flags };
    add(PSTRHTTP__FCGI_BEGIN_REQUEST, id, body, 8);
}

/* A whole request but its body; `length` may be NULL. */
static void add_request(
    unsigned id,
    int flags,
    const char *method,
    const char *uri,
    const char *length
) {
    char vars[512];
    size_t n = 0;

    n += pstrhttp__fcgi_put(vars + n, "REQUEST_METHOD", method);
    n += pstrhttp__fcgi_put(vars + n, "REQUEST_URI", uri);
    n += pstrhttp__fcgi_put(vars + n, "DOCUMENT_ROOT", "/srv");
    n += pstrhttp__fcgi_put(vars + n, "REMOTE_ADDR", "192.0.2.9");
    n += pstrhttp__fcgi_put(vars + n, "HTTPS", "on");
    if (length)
        n += pstrhttp__fcgi_put(vars + n, "CONTENT_LENGTH", length);
    add_begin(id, PSTRHTTP__FCGI_RESPONDER, flags);
    /* In two records. */
    add(PSTRHTTP__FCGI_PARAMS, id, vars, 20);
    add(PSTRHTTP__FCGI_PARAMS, id, vars + 20, n - 20);
    add(PSTRHTTP__FCGI_PARAMS, id, NULL, 0);
}

static void add_get(unsigned id, int flags, const char *uri) {
    add_request(id, flags, "GET", uri, NULL);
    add(PSTRHTTP__FCGI_STDIN, id, NULL, 0);
}

static int flush(struct client *c) {
    size_t pos = 0;

    while (pos < outLength) {
        pf_ssize_t n = pf_send(c->s, out + pos, outLength - pos, 0);
        if (n <= 0)
            return -1;
        pos += (size_t)n;
    }
    outLength = 0;
    return 0;
}

/* Reads one record. Returns its type, or -1. */
static int read_record(
    struct client *c, unsigned *id, char *data, size_t *length
) {
    const unsigned char *h = (const unsigned char *)c->buf;
    size_t n;
    int type;

    while (c->len < 8) {
        if (client_fill(c) <= 0)
            return -1;
    }
    n = (size_t)h[4] << 8 | h[5];
    while (c->len < 8 + n + h[6]) {
        if (client_fill(c) <= 0)
            return -1;
    }
    type = h[1];
    *id = (unsigned)h[2] << 8 | h[3];
    *length = n;
    memcpy(data, c->buf + 8, n);
    consume(c, 8 + n + h[6]);
    return h[0] == 1 ? type : -1;
}

struct result {
    char text[BIG + 1024]; /** STDOUT, NUL-terminated */
    size_t length;
    int status; /** `protocolStatus` */
};

/* Reads the response to request `id`. */
static int read_result(struct client *c, unsigned want, struct result *r) {
    static char data[65536];
    size_t n;
    unsigned id;
    int closed = 0;

    r->length = 0;
    for (;;) {
        int type = read_record(c, &id, data, &n);

        if (type < 0 || id != want)
            return -1;
        if (type == PSTRHTTP__FCGI_END_REQUEST) {
            r->text[r->length] = '\0';
            r->status = data[4];
            return n == 8 && (closed || r->status) ? 0 : -1;
        }
        if (type != PSTRHTTP__FCGI_STDOUT || closed
            || n >= sizeof(r->text) - r->length)
            return -1;
        closed = !n;
        memcpy(r->text + r->length, data, n);
        r->length += n;
    }
}

static int at_eof(struct client *c) {
    return c->len == 0 && client_fill(c) == 0;
}

static struct result res;

static const char *body(void) {
    const char *end = strstr(res.text, "\r\n\r\n");
    return end ? end + 4 : "";
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static int test_exchange(int seed, int i) {
    pstrhttp_t *srv = start_app();
    const char *data;
    struct client c;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);

    /* Two requests in one packet, with IDs of their own. */
    add_get(1, PSTRHTTP__FCGI_KEEP_CONN, "/hello");
    add_get(513, PSTRHTTP__FCGI_KEEP_CONN, "/info");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, PSTRHTTP__FCGI_COMPLETE);
    PF_ASSERT_ALWAYS_STR_EQ(
        res.text,
        "Status: 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 5\r\n\r\nhello"
    );
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 513, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "/srv|192.0.2.9|1");

    /* A body in pieces, then a response of many records. */
    add_request(1, PSTRHTTP__FCGI_KEEP_CONN, "POST", "/echo", "5");
    add(PSTRHTTP__FCGI_STDIN, 1, "he", 2);
    add(PSTRHTTP__FCGI_DATA, 1, "??", 2);
    add(PSTRHTTP__FCGI_STDIN, 1, "llo", 3);
    add(PSTRHTTP__FCGI_STDIN, 1, NULL, 0);
    add_get(1, 0, "/big");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "hello");
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    data = body();
    PF_ASSERT_ALWAYS_EQ(strlen(data), BIG);
    for (size_t k = 0; k < BIG; k++) {
        if (data[k] != pattern(k))
            PF_ASSERT_ALWAYS(!"body out of order");
    }

    /* Without FCGI_KEEP_CONN the application closes. */
    PF_ASSERT_ALWAYS(at_eof(&c));
    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_management(int seed, int i) {
    struct pstrhttp_opt opt;
    struct client c;
    pstrhttp_t *srv;
    char vars[128], data[1024];
    size_t n = 0;
    unsigned id;
    (void)seed, (void)i;

    base_options(&opt);
    opt.limits.maxConnections = 7;
    srv = start(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);

    n += pstrhttp__fcgi_put(vars + n, "FCGI_MPXS_CONNS", "");
    n += pstrhttp__fcgi_put(vars + n, "FCGI_OTHER", "");
    n += pstrhttp__fcgi_put(vars + n, "FCGI_MAX_CONNS", "");
    add(PSTRHTTP__FCGI_GET_VALUES, 0, vars, n);
    add(99, 0, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(
        read_record(&c, &id, data, &n), PSTRHTTP__FCGI_GET_VALUES_RESULT
    );
    PF_ASSERT_ALWAYS_EQ(id, 0);
    PF_ASSERT_ALWAYS_EQ(n, 35);
    PF_ASSERT_ALWAYS_EQ(
        memcmp(
            data,
            "\x0F\x01"
            "FCGI_MPXS_CONNS0"
            "\x0E\x01"
            "FCGI_MAX_CONNS7",
            35
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(
        read_record(&c, &id, data, &n), PSTRHTTP__FCGI_UNKNOWN_TYPE
    );
    PF_ASSERT_ALWAYS_EQ(data[0], 99);

    /* Another role is refused, and the connection goes on. */
    add_begin(1, 3, PSTRHTTP__FCGI_KEEP_CONN);
    add(PSTRHTTP__FCGI_PARAMS, 1, NULL, 0);
    add(PSTRHTTP__FCGI_STDIN, 1, NULL, 0);
    add_get(2, PSTRHTTP__FCGI_KEEP_CONN, "/hello");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, PSTRHTTP__FCGI_UNKNOWN_ROLE);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 2, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "hello");

    /* A request inside another one's body. */
    add_request(1, PSTRHTTP__FCGI_KEEP_CONN, "POST", "/echo", "2");
    add(PSTRHTTP__FCGI_STDIN, 1, "o", 1);
    add_get(2, PSTRHTTP__FCGI_KEEP_CONN, "/hello");
    add(PSTRHTTP__FCGI_STDIN, 1, "k", 1);
    add(PSTRHTTP__FCGI_STDIN, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 2, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, PSTRHTTP__FCGI_CANT_MPX);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "ok");
    client_close(&c);

    /* The same without FCGI_KEEP_CONN. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);
    add_begin(1, 2, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, PSTRHTTP__FCGI_UNKNOWN_ROLE);
    PF_ASSERT_ALWAYS(at_eof(&c));
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

/* Sends what `add` queued on a new connection and reads the result of
   request 1, or fails if the connection is closed. */
static int once(pstrhttp_t *srv) {
    struct client c;
    int rc;

    if (client_open(&c, pstrhttp_port(srv)))
        return -2;
    rc = flush(&c);
    if (!rc)
        rc = read_result(&c, 1, &res);
    client_close(&c);
    return rc;
}

static int test_bad_requests(int seed, int i) {
    struct pstrhttp_opt opt;
    pstrhttp_t *srv;
    static char junk[8192];
    (void)seed, (void)i;

    base_options(&opt);
    opt.limits.maxHeaders = 1024;
    opt.limits.headerTimeoutMs = 100;
    srv = start(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* No variables, too many, not all in time. */
    add_begin(1, 1, 0);
    add(PSTRHTTP__FCGI_PARAMS, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 400 ", 12), 0);
    add_begin(1, 1, 0);
    add(PSTRHTTP__FCGI_PARAMS, 1, junk, sizeof(junk));
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 431 ", 12), 0);
    add_begin(1, 1, 0);
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 408 ", 12), 0);

    /* A body that is shorter or longer than announced. */
    add_request(1, 0, "POST", "/echo", "5");
    add(PSTRHTTP__FCGI_STDIN, 1, "hell", 4);
    add(PSTRHTTP__FCGI_STDIN, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 400 ", 12), 0);
    add_request(1, 0, "POST", "/echo", "5");
    add(PSTRHTTP__FCGI_STDIN, 1, "hello!", 6);
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 400 ", 12), 0);

    /* Not FastCGI, a body before the variables, the same ID twice. */
    memcpy(out, "GET / HTTP/1.1\r\n\r\n", 18);
    outLength = 18;
    PF_ASSERT_ALWAYS_EQ(once(srv), -1);
    add_begin(1, 1, 0);
    add(PSTRHTTP__FCGI_STDIN, 1, "x", 1);
    PF_ASSERT_ALWAYS_EQ(once(srv), -1);
    add_begin(1, 1, 0);
    add_begin(1, 1, 0);
    PF_ASSERT_ALWAYS_EQ(once(srv), -1);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_unread_body(int seed, int i) {
    static char data[30000];
    pstrhttp_t *srv = start_app();
    struct client c;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);

    /* Nobody reads the body of a 404: dropped whole, or cut off by the
       next request, as a web server may do once it has the response. */
    add_request(1, PSTRHTTP__FCGI_KEEP_CONN, "POST", "/nope", "30000");
    add(PSTRHTTP__FCGI_STDIN, 1, data, sizeof(data));
    add(PSTRHTTP__FCGI_STDIN, 1, NULL, 0);
    add_request(1, PSTRHTTP__FCGI_KEEP_CONN, "POST", "/nope", "30000");
    add(PSTRHTTP__FCGI_STDIN, 1, data, 10);
    add_get(1, PSTRHTTP__FCGI_KEEP_CONN, "/hello");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 404 ", 12), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(strncmp(res.text, "Status: 404 ", 12), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "hello");

    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int wait_aborted(pstrhttp_ctx_t *ctx) {
    for (int k = 0; k < 5000 && !pstrhttp_aborted(ctx); k++)
        sleep_ms(1);
    return pstrhttp_aborted(ctx);
}

static int test_abort(int seed, int i) {
    pstrhttp_t *srv = start_app();
    pstrhttp_stream_t *s;
    pstrhttp_ctx_t *ctx;
    struct client c;
    int rc = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* Before all variables are here: answered, and the connection goes
       on. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);
    add_begin(1, 1, PSTRHTTP__FCGI_KEEP_CONN);
    add(PSTRHTTP__FCGI_ABORT_REQUEST, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    {
        char data[64];
        size_t n;
        unsigned id;
        PF_ASSERT_ALWAYS_EQ(
            read_record(&c, &id, data, &n), PSTRHTTP__FCGI_END_REQUEST
        );
    }

    /* A suspended exchange, with an unread body in front of the abort. */
    add_request(1, PSTRHTTP__FCGI_KEEP_CONN, "GET", "/slow", NULL);
    add(PSTRHTTP__FCGI_STDIN, 1, "extra", 5);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    WAIT_FOR(parked, ctx);
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    sleep_ms(20);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 0);
    add(PSTRHTTP__FCGI_ABORT_REQUEST, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS(wait_aborted(ctx));
    PF_ASSERT_ALWAYS(at_eof(&c));
    /* Variables outlive the connection. */
    PF_ASSERT_ALWAYS_NOT_NULL(pstrhttp_fastcgi_param(ctx, "DOCUMENT_ROOT"));
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);
    client_close(&c);

    /* The web server just hangs up, as most do. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);
    add_get(1, 0, "/slow");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    WAIT_FOR(parked, ctx);
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    client_close(&c);
    PF_ASSERT_ALWAYS(wait_aborted(ctx));
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);

    /* A stream. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, pstrhttp_port(srv)), 0);
    add_get(1, 0, "/stream");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    WAIT_FOR(streaming, s);
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "x", 1), 0);
    add(PSTRHTTP__FCGI_ABORT_REQUEST, 1, NULL, 0);
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    for (int k = 0; k < 5000 && rc != EPIPE; k++) {
        rc = pstrhttp_stream_write(s, "y", 1);
        sleep_ms(1);
    }
    PF_ASSERT_ALWAYS_EQ(rc, EPIPE);
    pstrhttp_stream_end(s);
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_unix_socket(int seed, int i) {
    struct pstrhttp_fastcgi_opt fopt = { .backend = PSTRHTTP_BACKEND_FASTCGI };
    struct pstrhttp_opt opt;
    char dir[512], path[600];
    struct client c = { 0 };
    pf_socket_t old;
    pf_stat_t info;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_tempdir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/s", dir);
    if (pf_unix_listen(&old, path, 0)) {
        pf_rmdir(dir);
        return pf_test_skip("no UNIX sockets here");
    }

    base_options(&opt);
    fopt.path = path;
    opt.backendOptions = &fopt;

    /* In use, then left behind. */
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EADDRINUSE);
    pf_socket_close(old);
    srv = start(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_port(srv), 0);

    PF_ASSERT_ALWAYS_EQ(pf_unix_connect(&c.s, path), 0);
    PF_ASSERT_ALWAYS_EQ(pf_socket_set_recv_timeout(c.s, 5000), 0);
    add_get(1, 0, "/hello");
    PF_ASSERT_ALWAYS_EQ(flush(&c), 0);
    PF_ASSERT_ALWAYS_EQ(read_result(&c, 1, &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "hello");
    client_close(&c);
    pstrhttp_close(srv);
    PF_ASSERT_ALWAYS(pf_lstat(path, &info) != 0);

    /* Other files are left alone. */
    PF_ASSERT_ALWAYS_EQ(pf_write_file(path, "x", 1, 0), 0);
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EADDRINUSE);
    PF_ASSERT_ALWAYS_EQ(pf_lstat(path, &info), 0);
    pf_unlink(path);
    pf_rmdir(dir);
    return PF_TEST_PASS;
}

static int test_allowed_peers(int seed, int i) {
    pstrhttp_t *srv;
    (void)seed, (void)i;

    /* The list of the FastCGI specification, read by `pstrhttp_open`. */
    if (pf_setenv("FCGI_WEB_SERVER_ADDRS", "192.0.2.1,127.0.0.11", 1))
        return pf_test_skip("can't set environment variables");
    srv = start_app();
    pf_setenv("FCGI_WEB_SERVER_ADDRS", "192.0.2.1, 127.0.0.1", 1);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    add_get(1, 0, "/hello");
    PF_ASSERT_ALWAYS(once(srv) != 0);
    pstrhttp_close(srv);

    srv = start_app();
    pf_unsetenv("FCGI_WEB_SERVER_ADDRS");
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    outLength = 0;
    add_get(1, 0, "/hello");
    PF_ASSERT_ALWAYS_EQ(once(srv), 0);
    PF_ASSERT_ALWAYS_STR_EQ(body(), "hello");
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int ignore(
    pstrhttp_ws_t *ws, enum pstrhttp_ws_type type, const char *data, size_t n
) {
    (void)ws, (void)type, (void)data, (void)n;
    return 0;
}

static int init_ws(pstrhttp_node_t *root, void *user) {
    static const struct pstrhttp_ws_vt vt = { .message = ignore };
    (void)user;
    pstrhttp_ws(root, "/ws", &vt);
    return 0;
}

static int test_no_websockets(int seed, int i) {
    struct pstrhttp_opt opt;
    (void)seed, (void)i;

    base_options(&opt);
    opt.init = init_ws;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, ENOTSUP);
    return PF_TEST_PASS;
}

const pf_test_t fastcgi_only_tests[] = {
    { test_exchange, "exchange" },
    { test_management, "management" },
    { test_bad_requests, "bad_requests" },
    { test_unread_body, "unread_body" },
    { test_abort, "abort" },
    { test_unix_socket, "unix_socket" },
    { test_allowed_peers, "allowed_peers" },
    { test_no_websockets, "no_websockets" },
    { 0 },
};
