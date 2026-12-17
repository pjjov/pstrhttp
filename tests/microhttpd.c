/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libmicrohttpd backend: a real server on 127.0.0.1, port 0, and a
    minimal blocking HTTP client. Skipped when the backend isn't built. */

#include "tests.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <errno.h>
#include <pstring/format.h>
#include <pstring/http.h>
#include <pstring/transform.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PSTRHTTP_HAS_MICROHTTPD
    #include <microhttpd.h>
    #include <pstring/http/microhttpd.h>
#endif

#define SKIP_UNLESS_BUILT()                                         \
    do {                                                            \
        if (!pstrhttp_has_backend(PSTRHTTP_BACKEND_MICROHTTPD))     \
            return pf_test_skip("libmicrohttpd backend not built"); \
    } while (0)

/* ------------------------------------------------------------------------ */
/* Client                                                                   */
/* ------------------------------------------------------------------------ */

struct client {
    pf_socket_t s;
    char buf[32768];
    size_t len;
};

struct reply {
    int status;
    char head[4096];
    char body[8192];
    size_t bodyLength;
};

static int client_open(struct client *c, int port) {
    char service[16];
    int rc;

    c->len = 0;
    snprintf(service, sizeof(service), "%d", port);
    rc = pf_tcp_connect(&c->s, "127.0.0.1", service, NULL);
    if (!rc)
        rc = pf_socket_set_recv_timeout(c->s, 5000);
    return rc;
}

static void client_close(struct client *c) {
    pf_socket_close(c->s);
    c->s = PF_SOCKET_INVALID;
}

static int client_send(struct client *c, const char *data) {
    size_t length = strlen(data);

    while (length) {
        pf_ssize_t n = pf_send(c->s, data, length, 0);
        if (n <= 0)
            return -1;
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

/* Reads more bytes; 0 on end of stream, -1 on error or timeout. */
static int client_fill(struct client *c) {
    pf_ssize_t n;

    if (c->len == sizeof(c->buf))
        return -1;
    n = pf_recv(c->s, c->buf + c->len, sizeof(c->buf) - c->len, 0);
    if (n < 0)
        return -1;
    c->len += (size_t)n;
    return n > 0;
}

/* Finds a header in a block of `Name: value\r\n` lines, ignoring case,
   and copies its value to a static buffer. */
static const char *find_header(const char *head, const char *name) {
    static char value[512];
    size_t length = strlen(name);
    const char *line = head;

    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t i;

        for (i = 0; i < length; i++) {
            char a = line[i], b = name[i];
            if (a >= 'A' && a <= 'Z')
                a += 32;
            if (b >= 'A' && b <= 'Z')
                b += 32;
            if (a != b)
                break;
        }

        if (i == length && line[length] == ':') {
            const char *v = line + length + 1;
            size_t n;

            while (*v == ' ')
                v++;
            n = eol ? (size_t)(eol - v) : strlen(v);
            if (n >= sizeof(value))
                n = sizeof(value) - 1;
            memcpy(value, v, n);
            value[n] = '\0';
            return value;
        }
        line = eol ? eol + 2 : NULL;
    }
    return NULL;
}

/* Returns the end of the response head in the buffer, or NULL. */
static const char *head_end(const struct client *c) {
    for (size_t i = 0; i + 4 <= c->len; i++) {
        if (memcmp(c->buf + i, "\r\n\r\n", 4) == 0)
            return c->buf + i;
    }
    return NULL;
}

/* Reads one response. `head` is true for a HEAD request: no body. */
static int client_read(struct client *c, struct reply *r, bool head) {
    const char *end, *cl;
    size_t headLength, bodyLength = 0;
    bool untilClose = false;
    int rc;

    memset(r, 0, sizeof(*r));
    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return -1;
    }

    headLength = (size_t)(end - c->buf) + 4;
    if (headLength >= sizeof(r->head)
        || sscanf(c->buf, "HTTP/1.%*d %d", &r->status) != 1)
        return -1;
    memcpy(r->head, c->buf, headLength);
    r->head[headLength] = '\0';

    cl = find_header(strstr(r->head, "\r\n") + 2, "Content-Length");
    if (head || r->status == 204 || r->status == 304)
        bodyLength = 0;
    else if (cl)
        bodyLength = (size_t)strtoull(cl, NULL, 10);
    else
        untilClose = true;

    for (;;) {
        if (!untilClose && c->len - headLength >= bodyLength)
            break;
        rc = client_fill(c);
        if (rc < 0)
            return -1;
        if (rc == 0) {
            if (!untilClose)
                return -1;
            bodyLength = c->len - headLength;
            break;
        }
    }

    if (bodyLength >= sizeof(r->body))
        return -1;
    memcpy(r->body, c->buf + headLength, bodyLength);
    r->body[bodyLength] = '\0';
    r->bodyLength = bodyLength;

    /* Keep what follows, for the next response on this connection. */
    memmove(
        c->buf,
        c->buf + headLength + bodyLength,
        c->len - headLength - bodyLength
    );
    c->len -= headLength + bodyLength;
    return 0;
}

static const char *reply_header(const struct reply *r, const char *name) {
    const char *first = strstr(r->head, "\r\n");
    return first ? find_header(first + 2, name) : NULL;
}

/* One request on a new connection. */
static int fetch(int port, const char *request, struct reply *r) {
    struct client c;
    int rc;

    if (client_open(&c, port))
        return -1;
    rc = client_send(&c, request);
    if (!rc)
        rc = client_read(&c, r, strncmp(request, "HEAD ", 5) == 0);
    client_close(&c);
    return rc;
}

static void sleep_ms(long ms) {
    pf_thrd_sleep(
        &(struct timespec) { ms / 1000, (ms % 1000) * 1000000 }, NULL
    );
}

static void consume(struct client *c, size_t n) {
    memmove(c->buf, c->buf + n, c->len - n);
    c->len -= n;
}

/* Reads one CRLF-terminated line, without the CRLF. */
static int read_line(struct client *c, char *line, size_t size) {
    for (;;) {
        for (size_t i = 0; i + 1 < c->len; i++) {
            if (c->buf[i] == '\r' && c->buf[i + 1] == '\n') {
                if (i >= size)
                    return -1;
                memcpy(line, c->buf, i);
                line[i] = '\0';
                consume(c, i + 2);
                return 0;
            }
        }
        if (client_fill(c) <= 0)
            return -1;
    }
}

/* Reads a chunked response, of any length, into `body`. Returns -1 if
   the connection ends before the last chunk. */
static int read_chunked(struct client *c, struct reply *r, pstring_t *body) {
    const char *end, *te;
    char line[64];
    size_t headLength;

    memset(r, 0, sizeof(*r));
    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return -1;
    }
    headLength = (size_t)(end - c->buf) + 4;
    if (headLength >= sizeof(r->head)
        || sscanf(c->buf, "HTTP/1.%*d %d", &r->status) != 1)
        return -1;
    memcpy(r->head, c->buf, headLength);
    r->head[headLength] = '\0';
    consume(c, headLength);

    te = reply_header(r, "Transfer-Encoding");
    if (!te || strcmp(te, "chunked") != 0)
        return -1;

    for (;;) {
        size_t size;

        if (read_line(c, line, sizeof(line)))
            return -1;
        size = (size_t)strtoull(line, NULL, 16);
        if (size == 0)
            return read_line(c, line, sizeof(line)); /* No trailers */

        while (size) {
            size_t take;

            if (!c->len && client_fill(c) <= 0)
                return -1;
            take = c->len < size ? c->len : size;
            if (pstrcatb(body, c->buf, take))
                return -1;
            consume(c, take);
            size -= take;
        }
        if (read_line(c, line, sizeof(line)) || line[0])
            return -1;
    }
}

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

/* The context of the last exchange that suspended, for the test thread
   to finish. */
static PF_ATOMIC(pstrhttp_ctx_t *) parked;

static pstrhttp_ctx_t *wait_parked(void) {
    for (int i = 0; i < 5000; i++) {
        pstrhttp_ctx_t *ctx = PF_ATOMIC_EXCHANGE(&parked, NULL);
        if (ctx)
            return ctx;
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

static int info(pstrhttp_ctx_t *ctx) {
    const pstring_t *addr = pstrhttp_remote_addr(ctx);
    const pstring_t *q = pstrhttp_query(ctx, "x", 0);
    const pstring_t *h = pstrhttp_header(ctx, "x-test", 0);
    char text[256];
    int n;

    n = snprintf(
        text,
        sizeof(text),
        "%.*s|%.*s|%.*s|%s",
        (int)pstrlen(addr),
        pstrbuf(addr),
        q ? (int)pstrlen(q) : 1,
        q ? pstrbuf(q) : "-",
        h ? (int)pstrlen(h) : 1,
        h ? pstrbuf(h) : "-",
        pstrhttp_is_secure(ctx) ? "tls" : "plain"
    );
    return pstrhttp_send(ctx, 200, NULL, text, (size_t)n);
}

static int slow(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    PF_ATOMIC_STORE(&parked, ctx);
    return rc;
}

static int hold(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    PF_ATOMIC_STORE(&parked, ctx);
    return rc;
}

static int native(pstrhttp_ctx_t *ctx) {
#ifdef PSTRHTTP_HAS_MICROHTTPD
    bool ok = pstrhttp_microhttpd_connection(ctx) != NULL
        && pstrhttp_microhttpd_daemon(pstrhttp_server(ctx)) != NULL;
    return pstrhttp_send(ctx, ok ? 200 : 500, NULL, NULL, 0);
#else
    return pstrhttp_send(ctx, 500, NULL, NULL, 0);
#endif
}

static int upload_part(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
) {
    pstring_t *out = pstrhttp_res_body(ctx);

    if (!part)
        return 0;
    if (length == 0)
        return pstrfmt(out, "=%P;", part->name) ? ENOMEM : 0;
    return pstrcatb(out, data, length) ? ENOMEM : 0;
}

static int uploaded(pstrhttp_ctx_t *ctx) {
    pstrhttp_status(ctx, 200);
    return PSTRHTTP_END;
}

/* The stream of `/stream`, for the test thread to write. */
static struct {
    PF_ATOMIC(pstrhttp_stream_t *) stream;
    pstrhttp_ctx_t *ctx;
    PF_ATOMIC(int) notified;
    PF_ATOMIC(int) aborted;
} st;

static void on_notify(pstrhttp_stream_t *s, void *user) {
    (void)s;
    if (pstrhttp_aborted(user))
        PF_ATOMIC_STORE(&st.aborted, 1);
    PF_ATOMIC_FETCH_ADD(&st.notified, 1);
}

static int streamed(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    pstrhttp_set_header(ctx, "Content-Type", "text/event-stream");
    pstrhttp_stream_notify(s, on_notify, ctx);
    st.ctx = ctx;
    PF_ATOMIC_STORE(&st.stream, s);
    return PSTRHTTP_END;
}

static pstrhttp_stream_t *wait_stream(void) {
    for (int i = 0; i < 5000; i++) {
        pstrhttp_stream_t *s = PF_ATOMIC_EXCHANGE(&st.stream, NULL);
        if (s)
            return s;
        sleep_ms(1);
    }
    return NULL;
}

/* Opens `GET /stream` on a new connection and returns its stream. */
static pstrhttp_stream_t *open_stream(struct client *c, int port) {
    PF_ATOMIC_STORE(&st.notified, 0);
    PF_ATOMIC_STORE(&st.aborted, 0);
    if (client_open(c, port)
        || client_send(c, "GET /stream HTTP/1.1\r\nHost: x\r\n\r\n"))
        return NULL;
    return wait_stream();
}

/* A file for `/file`, set by the test using it. */
static char file_path[600];

static int serve_file(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send_file(ctx, file_path, 0);
}

/* WebSocket echo; "bye" makes the server close. */
static int ws_echo(
    pstrhttp_ws_t *ws, enum pstrhttp_ws_type type, const char *data, size_t n
) {
    if (n == 3 && memcmp(data, "bye", 3) == 0) {
        pstrhttp_ws_close(ws, 4000, "bye");
        return 0;
    }
    return pstrhttp_ws_send(ws, type, data, n);
}

static PF_ATOMIC(int) ws_closed_code;

static void ws_on_close(pstrhttp_ws_t *ws, int code, const pstring_t *reason) {
    (void)ws, (void)reason;
    PF_ATOMIC_STORE(&ws_closed_code, code);
}

static const struct pstrhttp_ws_vt ws_vt = {
    .message = ws_echo,
    .close = ws_on_close,
};

static int init_app(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *small, *held;
    (void)user;

    pstrhttp_ws(root, "/ws", &ws_vt);
    pstrhttp_route(root, PSTRHTTP_GET, "/hello", hello);
    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_route(root, PSTRHTTP_GET, "/info", info);
    pstrhttp_route(root, PSTRHTTP_GET, "/slow", slow);
    pstrhttp_route(root, PSTRHTTP_GET, "/native", native);
    pstrhttp_route(root, PSTRHTTP_GET, "/file", serve_file);
    pstrhttp_route(root, PSTRHTTP_GET, "/stream", streamed);
    pstrhttp_body_multipart(
        pstrhttp_route(root, PSTRHTTP_POST, "/upload", uploaded),
        upload_part,
        1 << 16
    );

    small = pstrhttp_group(root, "/small");
    pstrhttp_body_limit(small, 8);
    pstrhttp_route(small, PSTRHTTP_POST, "/echo", echo);

    held = pstrhttp_group(root, "/held");
    pstrhttp_use(held, PSTRHTTP_PHASE_BEFORE, hold);
    pstrhttp_route(held, PSTRHTTP_POST, "/echo", echo);
    return 0;
}

static void base_options(struct pstrhttp_opt *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->backend = PSTRHTTP_BACKEND_MICROHTTPD;
    opt->address = "127.0.0.1";
    opt->init = init_app;
}

/* Opens and starts the test app. Returns NULL on failure. */
static pstrhttp_t *start_app(int *port) {
    struct pstrhttp_opt opt;
    pstrhttp_t *srv;

    base_options(&opt);
    srv = pstrhttp_open(&opt);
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
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static int test_get(int seed, int i) {
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS(port > 0);

    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello");
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Content-Length"), "5");
    PF_ASSERT_ALWAYS_STR_EQ(
        reply_header(&r, "Content-Type"), "text/plain; charset=utf-8"
    );

    /* The raw target reaches the core: decoded path and query. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /hel%6Co HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "GET /info?x=a%20b HTTP/1.1\r\nHost: x\r\nX-Test: yes\r\n\r\n",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "127.0.0.1|a b|yes|plain");

    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /native HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_errors(int seed, int i) {
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /nope HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 404);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "Not Found");

    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /hello HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\nhi",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 405);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Allow"), "GET, HEAD");

    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /a/%2F HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 400);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_bodies(int seed, int i) {
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n"
            "hello world",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello world");

    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
            "\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello world");

    /* Empty chunked body. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
            "\r\n0\r\n\r\n",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_EQ(r.bodyLength, 0);

    /* Over the limit: announced, then found while reading. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /small/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n"
            "\r\nhello world",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 413);
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /small/echo HTTP/1.1\r\nHost: x\r\n"
            "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n"
            "0\r\n\r\n",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 413);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_multipart(int seed, int i) {
    /* Chunks split the delimiter and the headers. */
    static const char *const pieces[] = {
        "--B0\r\nContent-Disposition: form-da",
        "ta; name=a\r\n\r\nfirst\r\n--B",
        "0\r\n",
        "Content-Disposition: form-data; name=b\r\n\r\n\r\n",
        "second\r\n--B0--\r\n",
    };
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    char chunk[128];
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /upload HTTP/1.1\r\nHost: x\r\n"
            "Content-Type: multipart/form-data; boundary=B0\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
        ),
        0
    );
    /* The pauses make separate reads, so the parser gets pieces. */
    for (size_t k = 0; k < sizeof(pieces) / sizeof(*pieces); k++) {
        snprintf(
            chunk, sizeof(chunk), "%zx\r\n%s\r\n", strlen(pieces[k]), pieces[k]
        );
        PF_ASSERT_ALWAYS_EQ(client_send(&c, chunk), 0);
        sleep_ms(5);
    }
    PF_ASSERT_ALWAYS_EQ(client_send(&c, "0\r\n\r\n"), 0);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "first=a;\r\nsecond=b;");

    /* Malformed: 400, and the connection stays usable or closes. */
    client_close(&c);
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "POST /upload HTTP/1.1\r\nHost: x\r\n"
            "Content-Type: multipart/form-data; boundary=B0\r\n"
            "Content-Length: 8\r\n\r\n--B0junk",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 400);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_file(int seed, int i) {
    char dir[512];
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    PF_ASSERT_ALWAYS_EQ(test_tempdir(dir, sizeof(dir)), 0);
    snprintf(file_path, sizeof(file_path), "%s/f.txt", dir);
    PF_ASSERT_ALWAYS_EQ(pf_write_file(file_path, "0123456789", 10, 0), 0);

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    /* Whole, ranged and HEAD on one connection: framing must hold. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "GET /file HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "0123456789");
    PF_ASSERT_ALWAYS_STR_EQ(
        reply_header(&r, "Content-Type"), "text/plain; charset=utf-8"
    );

    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c, "GET /file HTTP/1.1\r\nHost: x\r\nRange: bytes=3-5\r\n\r\n"
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 206);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "345");
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Content-Range"), "bytes 3-5/10");

    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "HEAD /file HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, true), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Content-Length"), "10");

    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello");

    client_close(&c);
    pstrhttp_close(srv);
    pf_unlink(file_path);
    pf_rmdir(dir);
    return PF_TEST_PASS;
}

static int test_keep_alive_and_head(int seed, int i) {
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    /* HEAD announces the GET length without a body: the next response on
       the connection parses only if nothing followed. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "HEAD /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, true), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Content-Length"), "5");

    for (int k = 0; k < 3; k++) {
        PF_ASSERT_ALWAYS_EQ(
            client_send(&c, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
        );
        PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
        PF_ASSERT_ALWAYS_EQ(r.status, 200);
        PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello");
    }

    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_suspend(int seed, int i) {
    struct client c;
    struct reply r;
    pstrhttp_ctx_t *ctx;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* Suspended handler, finished from this thread. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "GET /slow HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);

    /* Other connections are served meanwhile. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);

    pstrhttp_resume(ctx, pstrhttp_send(ctx, 202, NULL, "late", 4));
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 202);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "late");

    /* Suspended BEFORE hook: the body is read after the resume. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /held/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n"
            "\r\nbody"
        ),
        0
    );
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "body");

    /* Resumed with an error. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /held/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n"
            "\r\nbody"
        ),
        0
    );
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    pstrhttp_resume(ctx, pstrhttp_throw(ctx, 403, "no"));
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 403);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "no");

    client_close(&c);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

struct closer {
    pstrhttp_t *srv;
    unsigned timeoutMs;
    PF_ATOMIC(int) done;
};

static int close_thread(void *arg) {
    struct closer *cl = arg;

    pstrhttp_stop(cl->srv, cl->timeoutMs);
    pstrhttp_close(cl->srv);
    PF_ATOMIC_STORE(&cl->done, 1);
    return 0;
}

/* Parks `GET /slow` on a new connection. */
static pstrhttp_ctx_t *park_slow(struct client *c, int port) {
    if (client_open(c, port)
        || client_send(c, "GET /slow HTTP/1.1\r\nHost: x\r\n\r\n"))
        return NULL;
    return wait_parked();
}

static int test_stop_graceful(int seed, int i) {
    struct closer cl = { .timeoutMs = 60000 };
    struct client c;
    struct reply r;
    pstrhttp_ctx_t *ctx;
    pf_thrd_t thread;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    cl.srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(cl.srv);
    ctx = park_slow(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);

    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, close_thread, &cl), pf_thrd_success
    );
    sleep_ms(50);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 0);

    /* Within the timeout the parked exchange completes normally. */
    pstrhttp_resume(ctx, pstrhttp_send(ctx, 200, NULL, "bye", 3));
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "bye");

    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 1);
    client_close(&c);
    return PF_TEST_PASS;
}

static int test_stop_cancels_parked(int seed, int i) {
    struct closer cl = { .timeoutMs = 0 };
    struct client c;
    struct reply r;
    pstrhttp_ctx_t *ctx;
    pf_thrd_t thread;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    cl.srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(cl.srv);
    ctx = park_slow(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);

    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, close_thread, &cl), pf_thrd_success
    );

    /* The connection is closed without a response, the exchange is
       aborted, and close waits for the resume the context is owed. */
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), -1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 1);
    sleep_ms(50);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 0);

    /* The context still works until then. */
    pstrhttp_resume(ctx, pstrhttp_send(ctx, 200, NULL, "late", 4));
    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 1);
    client_close(&c);
    return PF_TEST_PASS;
}

struct runner {
    pstrhttp_t *srv;
    int result;
};

static int run_thread(void *arg) {
    struct runner *rn = arg;
    rn->result = pstrhttp_run(rn->srv);
    return 0;
}

static int test_run_stop(int seed, int i) {
    struct pstrhttp_opt opt;
    struct runner rn = { 0 };
    struct reply r;
    pf_thrd_t thread;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    base_options(&opt);

    /* A stop before run makes run return at once. */
    rn.srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(rn.srv);
    pstrhttp_stop(rn.srv, 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_run(rn.srv), 0);
    pstrhttp_close(rn.srv);

    rn.srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(rn.srv);
    port = pstrhttp_port(rn.srv);
    rn.result = -1;
    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, run_thread, &rn), pf_thrd_success
    );

    /* The socket is bound by open, so this works however run races. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);

    pstrhttp_stop(rn.srv, 0);
    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(rn.result, 0);
    pstrhttp_close(rn.srv);
    return PF_TEST_PASS;
}

static int test_stop_timeout(int seed, int i) {
    struct pstrhttp_opt opt;
    struct runner rn = { 0 };
    struct client c;
    struct reply r;
    pstrhttp_ctx_t *ctx;
    pf_thrd_t thread;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    base_options(&opt);
    rn.srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(rn.srv);
    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, run_thread, &rn), pf_thrd_success
    );
    ctx = park_slow(&c, pstrhttp_port(rn.srv));
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);

    /* A long timeout keeps the exchange; a second stop shortens it. */
    pstrhttp_stop(rn.srv, 60000);
    sleep_ms(50);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 0);
    pstrhttp_stop(rn.srv, 0);

    /* Run returns once the connection is cancelled, before the resume. */
    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(rn.result, 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 1);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), -1);

    pstrhttp_resume(ctx, PSTRHTTP_NEXT);
    pstrhttp_close(rn.srv);
    client_close(&c);
    return PF_TEST_PASS;
}

static int test_stream(int seed, int i) {
    pstring_t body = { 0 };
    pstrhttp_stream_t *s;
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    s = open_stream(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(s);

    /* Pauses let the reader run dry and sleep in between. */
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "hello ", 6), 0);
    sleep_ms(30);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "world\n", 6), 0);
    sleep_ms(30);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_event(s, "e", NULL, "x"), 0);
    pstrhttp_stream_end(s);

    PF_ASSERT_ALWAYS_EQ(read_chunked(&c, &r, &body), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(
        reply_header(&r, "Content-Type"), "text/event-stream"
    );
    PF_ASSERT_ALWAYS(
        pstrequals(&body, "hello world\nevent: e\ndata: x\n\n", 0)
        == PSTRING_TRUE
    );
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 0);

    /* The connection is still usable. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello");

    client_close(&c);
    pstrfree(&body);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

#define BIG_WRITES 2000
#define BIG_SIZE 3000

static char pattern(size_t k) { return (char)('a' + (k * 7 + k / 13) % 26); }

static PF_ATOMIC(int) big_full; /** EAGAIN was seen */

/* Writes BIG_WRITES * BIG_SIZE bytes, waiting for room on EAGAIN. */
static int big_writer(void *arg) {
    pstrhttp_stream_t *s = arg;
    char chunk[BIG_SIZE];
    size_t pos = 0;
    int rc = 0;

    for (int w = 0; w < BIG_WRITES && !rc; w++) {
        for (size_t k = 0; k < BIG_SIZE; k++)
            chunk[k] = pattern(pos + k);
        while ((rc = pstrhttp_stream_write(s, chunk, BIG_SIZE)) == EAGAIN) {
            PF_ATOMIC_STORE(&big_full, 1);
            pf_thrd_yield();
        }
        pos += BIG_SIZE;
    }
    pstrhttp_stream_end(s);
    return rc;
}

static int test_stream_big(int seed, int i) {
    pstring_t body = { 0 };
    pstrhttp_stream_t *s;
    struct client c;
    struct reply r;
    pf_thrd_t thread;
    pstrhttp_t *srv;
    int port, result = -1;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    s = open_stream(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ATOMIC_STORE(&big_full, 0);
    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, big_writer, s), pf_thrd_success
    );

    /* Not reading for a while fills the socket buffers, then the queue. */
    sleep_ms(200);
    PF_ASSERT_ALWAYS_EQ(read_chunked(&c, &r, &body), 0);
    pf_thrd_join(thread, &result);
    PF_ASSERT_ALWAYS_EQ(result, 0);
    PF_ASSERT_ALWAYS_EQ(pstrlen(&body), (size_t)BIG_WRITES * BIG_SIZE);
    for (size_t k = 0; k < pstrlen(&body); k++) {
        if (pstrbuf(&body)[k] != pattern(k))
            PF_ASSERT_ALWAYS(!"stream data out of order");
    }
    /* Room after EAGAIN is announced. */
    if (PF_ATOMIC_LOAD(&big_full))
        PF_ASSERT_ALWAYS(PF_ATOMIC_LOAD(&st.notified) > 0);
    else
        fprintf(stderr, "# stream_big: the queue never ran full\n");
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 0);

    client_close(&c);
    pstrfree(&body);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_stream_disconnect(int seed, int i) {
    pstrhttp_stream_t *s;
    struct client c;
    pstrhttp_t *srv;
    int port, rc = 0;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    s = open_stream(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "first", 5), 0);
    client_close(&c);

    /* Noticed at a later write, once sending fails. */
    for (int k = 0; k < 500 && rc != EPIPE; k++) {
        rc = pstrhttp_stream_write(s, "more", 4);
        PF_ASSERT_ALWAYS(rc == 0 || rc == EAGAIN || rc == EPIPE);
        sleep_ms(10);
    }
    PF_ASSERT_ALWAYS_EQ(rc, EPIPE);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.notified), 1);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 1);
    pstrhttp_stream_end(s);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_stream_stop(int seed, int i) {
    struct closer cl = { .timeoutMs = 0 };
    pstring_t body = { 0 };
    pstrhttp_stream_t *s;
    struct client c;
    struct reply r;
    pf_thrd_t thread;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    cl.srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(cl.srv);
    s = open_stream(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "partial", 7), 0);
    sleep_ms(30); /* The reader sends it and sleeps */

    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, close_thread, &cl), pf_thrd_success
    );

    /* The response ends without its last chunk. */
    PF_ASSERT_ALWAYS_EQ(read_chunked(&c, &r, &body), -1);
    PF_ASSERT_ALWAYS(pstrequals(&body, "partial", 0) == PSTRING_TRUE);
    for (int k = 0; k < 500 && !PF_ATOMIC_LOAD(&st.notified); k++)
        sleep_ms(1);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.notified), 1);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "x", 1), EPIPE);

    /* Close waits for the end of the stream. */
    sleep_ms(50);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 0);
    pstrhttp_stream_end(s);
    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&cl.done), 1);

    client_close(&c);
    pstrfree(&body);
    return PF_TEST_PASS;
}

/* Same app with handlers on two workers. */
static pstrhttp_t *start_workers(int *port) {
    struct pstrhttp_opt opt;
    pstrhttp_t *srv;

    base_options(&opt);
    opt.workers = 2;
    srv = pstrhttp_open(&opt);
    if (!srv)
        return NULL;
    if (pstrhttp_start(srv)) {
        pstrhttp_close(srv);
        return NULL;
    }
    *port = pstrhttp_port(srv);
    return srv;
}

static int test_workers(int seed, int i) {
    struct client c;
    struct reply r;
    pstrhttp_ctx_t *ctx;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_workers(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);

    for (int k = 0; k < 3; k++) {
        PF_ASSERT_ALWAYS_EQ(
            client_send(&c, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
        );
        PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
        PF_ASSERT_ALWAYS_EQ(r.status, 200);
        PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello");
    }

    /* The body is read on the I/O thread between two worker runs. */
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n"
            "hello world"
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "hello world");

    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /small/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n"
            "\r\nhello world"
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 413);
    client_close(&c);

    /* A BEFORE hook suspended on a worker, resumed from here. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(
            &c,
            "POST /held/echo HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n"
            "\r\nbody"
        ),
        0
    );
    ctx = wait_parked();
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(r.body, "body");
    client_close(&c);

    /* Cancelled while suspended on a worker. */
    ctx = park_slow(&c, port);
    PF_ASSERT_ALWAYS_NOT_NULL(ctx);
    pstrhttp_stop(srv, 0);
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), -1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_aborted(ctx), 1);
    pstrhttp_resume(ctx, PSTRHTTP_NEXT);
    client_close(&c);

    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

static int test_user_socket(int seed, int i) {
    struct pstrhttp_opt opt;
    pf_sockaddr_t addr;
    struct reply r;
    pf_socket_t s;
    pstrhttp_t *srv;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    PF_ASSERT_ALWAYS_EQ(pf_tcp_listen(&s, "127.0.0.1", "0", 0), 0);
    PF_ASSERT_ALWAYS_EQ(pf_getsockname(s, &addr), 0);

    base_options(&opt);
    opt.flags = PSTRHTTP_OPT_SOCKET;
    opt.socket = (int)s;
    srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    port = pstrhttp_port(srv);
    PF_ASSERT_ALWAYS_EQ(port, pf_sockaddr_port(&addr));
    PF_ASSERT_ALWAYS_EQ(pstrhttp_start(srv), 0);

    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 200);
    pstrhttp_close(srv);

    /* The socket is still the caller's. */
    PF_ASSERT_ALWAYS_EQ(pf_getsockname(s, &addr), 0);
    PF_ASSERT_ALWAYS_EQ(pf_socket_close(s), 0);
    return PF_TEST_PASS;
}

static int test_options(int seed, int i) {
    struct pstrhttp_opt opt;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

#ifdef PSTRHTTP_HAS_MICROHTTPD
    {
        struct pstrhttp_microhttpd_opt mopt = {
            .backend = PSTRHTTP_BACKEND_MICROHTTPD,
            .flags = MHD_USE_THREAD_PER_CONNECTION,
        };

        base_options(&opt);
        opt.backendOptions = &mopt;
        errno = 0;
        PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
        PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    }

    base_options(&opt);
    opt.tls.certFile = "/nonexistent/cert.pem";
    opt.tls.keyFile = "/nonexistent/key.pem";
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    if (MHD_is_feature_supported(MHD_FEATURE_TLS) == MHD_YES)
        PF_ASSERT_ALWAYS_EQ(errno, ENOENT);
    else
        PF_ASSERT_ALWAYS_EQ(errno, ENOTSUP);
#endif

    base_options(&opt);
    opt.port = 70000;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* WebSockets                                                               */
/* ------------------------------------------------------------------------ */

#define WS_HANDSHAKE                                  \
    "GET /ws HTTP/1.1\r\n"                            \
    "Host: localhost\r\n"                             \
    "Upgrade: websocket\r\n"                          \
    "Connection: Upgrade\r\n"                         \
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" \
    "Sec-WebSocket-Version: 13\r\n"                   \
    "\r\n"

/* Writes a masked client frame to `out`; returns its length. */
static size_t ws_frame(char *out, unsigned b0, const char *data, size_t n) {
    static const unsigned char mask[4] = { 0xA1, 0xB2, 0xC3, 0xD4 };
    size_t k = 0;

    out[k++] = (char)b0;
    if (n < 126) {
        out[k++] = (char)(0x80 | n);
    } else {
        out[k++] = (char)(0x80 | 126);
        out[k++] = (char)(n >> 8);
        out[k++] = (char)n;
    }
    memcpy(out + k, mask, 4);
    k += 4;
    for (size_t j = 0; j < n; j++)
        out[k++] = (char)(data[j] ^ mask[j & 3]);
    return k;
}

static int ws_send_frame(struct client *c, unsigned b0, const char *data) {
    char buf[1024];
    size_t n = ws_frame(buf, b0, data, strlen(data));

    return pf_send(c->s, buf, n, 0) == (pf_ssize_t)n ? 0 : -1;
}

/* Reads the 101 head; frames that follow stay in the buffer. */
static int ws_open(struct client *c, const char *request, struct reply *r) {
    const char *end;
    size_t headLength;

    if (client_send(c, request))
        return -1;
    memset(r, 0, sizeof(*r));
    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return -1;
    }
    headLength = (size_t)(end - c->buf) + 4;
    if (headLength >= sizeof(r->head)
        || sscanf(c->buf, "HTTP/1.%*d %d", &r->status) != 1)
        return -1;
    memcpy(r->head, c->buf, headLength);
    consume(c, headLength);
    return 0;
}

/* Reads one server frame into `data` (NUL-terminated). Returns the
   opcode, or -1. */
static int ws_read(struct client *c, char *data, size_t size) {
    size_t n, head = 2;
    int opcode;

    while (c->len < 2) {
        if (client_fill(c) <= 0)
            return -1;
    }
    n = (unsigned char)c->buf[1] & 0x7F;
    if (n == 126)
        head = 4;
    while (c->len < head) {
        if (client_fill(c) <= 0)
            return -1;
    }
    if (n == 126)
        n = ((size_t)(unsigned char)c->buf[2] << 8) | (unsigned char)c->buf[3];
    if (n >= size || n == 127)
        return -1;
    while (c->len < head + n) {
        if (client_fill(c) <= 0)
            return -1;
    }
    opcode = c->buf[0] & 0x0F;
    memcpy(data, c->buf + head, n);
    data[n] = '\0';
    consume(c, head + n);
    return opcode;
}

/* The server closed the connection. */
static bool ws_eof(struct client *c) {
    char data[256];
    return ws_read(c, data, sizeof(data)) == -1 && c->len == 0;
}

static int test_ws(int seed, int i) {
    char request[sizeof(WS_HANDSHAKE) + 16], data[512];
    struct client c;
    struct reply r;
    pstrhttp_t *srv;
    size_t n;
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    srv = start_app(&port);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ATOMIC_STORE(&ws_closed_code, 0);

    /* Not a handshake: 426 says what it takes. */
    PF_ASSERT_ALWAYS_EQ(
        fetch(port, "GET /ws HTTP/1.1\r\nHost: x\r\n\r\n", &r), 0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 426);
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Upgrade"), "websocket");

    /* A request first, then the handshake on the same connection, with
       a frame in the same packet. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(
        client_send(&c, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 0
    );
    PF_ASSERT_ALWAYS_EQ(client_read(&c, &r, false), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 200);

    n = strlen(WS_HANDSHAKE);
    memcpy(request, WS_HANDSHAKE, n);
    n += ws_frame(request + n, 0x81, "early", 5);
    request[n] = '\0';
    PF_ASSERT_ALWAYS_EQ(ws_open(&c, request, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 101);
    PF_ASSERT_ALWAYS_STR_EQ(
        reply_header(&r, "Sec-WebSocket-Accept"), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
    );
    PF_ASSERT_ALWAYS_STR_EQ(reply_header(&r, "Upgrade"), "websocket");
    PF_ASSERT_ALWAYS_NULL(reply_header(&r, "Content-Length"));
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 1);
    PF_ASSERT_ALWAYS_STR_EQ(data, "early");

    /* Echo, a 16-bit length, ping. */
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x81, "hello"), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 1);
    PF_ASSERT_ALWAYS_STR_EQ(data, "hello");
    memset(data, 'x', 300);
    data[300] = '\0';
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x82, data), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 2);
    PF_ASSERT_ALWAYS_EQ(strlen(data), 300);
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x89, "p"), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 10);
    PF_ASSERT_ALWAYS_STR_EQ(data, "p");

    /* The server closes; the client answers. */
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x81, "bye"), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 8);
    PF_ASSERT_ALWAYS_EQ(
        memcmp(
            data,
            "\x0F\xA0"
            "bye",
            5
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x88, ""), 0);
    PF_ASSERT_ALWAYS(ws_eof(&c));
    client_close(&c);

    /* The client closes. */
    PF_ASSERT_ALWAYS_EQ(client_open(&c, port), 0);
    PF_ASSERT_ALWAYS_EQ(ws_open(&c, WS_HANDSHAKE, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 101);
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&c, 0x88, "\x03\xE8"), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&c, data, sizeof(data)), 8);
    PF_ASSERT_ALWAYS(ws_eof(&c));
    client_close(&c);
    for (int k = 0; k < 100 && PF_ATOMIC_LOAD(&ws_closed_code) != 1000; k++)
        sleep_ms(10);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&ws_closed_code), 1000);

    /* A handshake with a body is refused (and libmicrohttpd closes). */
    PF_ASSERT_ALWAYS_EQ(
        fetch(
            port,
            "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\nContent-Length: 2\r\n\r\nhi",
            &r
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(r.status, 400);

    pstrhttp_stop(srv, 0);
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

/* Shutdown: a client that answers the going-away close, and one that
   doesn't and is dropped at the stop timeout. */
static int test_ws_stop(int seed, int i) {
    struct pstrhttp_opt opt;
    struct runner rn = { 0 };
    struct client a, b;
    struct reply r;
    pf_thrd_t thread;
    char data[256];
    int port;
    (void)seed, (void)i;
    SKIP_UNLESS_BUILT();

    base_options(&opt);
    rn.srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(rn.srv);
    port = pstrhttp_port(rn.srv);
    PF_ASSERT_ALWAYS_EQ(
        pf_thrd_create(&thread, run_thread, &rn), pf_thrd_success
    );

    PF_ASSERT_ALWAYS_EQ(client_open(&a, port), 0);
    PF_ASSERT_ALWAYS_EQ(ws_open(&a, WS_HANDSHAKE, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 101);
    PF_ASSERT_ALWAYS_EQ(client_open(&b, port), 0);
    PF_ASSERT_ALWAYS_EQ(ws_open(&b, WS_HANDSHAKE, &r), 0);
    PF_ASSERT_ALWAYS_EQ(r.status, 101);

    pstrhttp_stop(rn.srv, 300);
    PF_ASSERT_ALWAYS_EQ(ws_read(&a, data, sizeof(data)), 8);
    PF_ASSERT_ALWAYS_EQ(memcmp(data, "\x03\xE9", 2), 0);
    PF_ASSERT_ALWAYS_EQ(ws_read(&b, data, sizeof(data)), 8);
    PF_ASSERT_ALWAYS_EQ(ws_send_frame(&a, 0x88, "\x03\xE9"), 0);
    PF_ASSERT_ALWAYS(ws_eof(&a));

    /* `b` stays quiet: dropped at the timeout, then run returns. */
    PF_ASSERT_ALWAYS(ws_eof(&b));
    pf_thrd_join(thread, NULL);
    PF_ASSERT_ALWAYS_EQ(rn.result, 0);

    pstrhttp_close(rn.srv);
    client_close(&a);
    client_close(&b);
    return PF_TEST_PASS;
}

const pf_test_t microhttpd_tests[] = {
    { test_get, "get" },
    { test_errors, "errors" },
    { test_bodies, "bodies" },
    { test_multipart, "multipart" },
    { test_file, "file" },
    { test_keep_alive_and_head, "keep_alive_and_head" },
    { test_suspend, "suspend" },
    { test_stop_graceful, "stop_graceful" },
    { test_stop_cancels_parked, "stop_cancels_parked" },
    { test_run_stop, "run_stop" },
    { test_stop_timeout, "stop_timeout" },
    { test_stream, "stream" },
    { test_stream_big, "stream_big" },
    { test_stream_disconnect, "stream_disconnect" },
    { test_stream_stop, "stream_stop" },
    { test_workers, "workers" },
    { test_user_socket, "user_socket" },
    { test_options, "options" },
    { test_ws, "ws" },
    { test_ws_stop, "ws_stop" },
    { 0 },
};
