/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket connections without a network backend: a test backend
    whose `upgrade` creates a socket pair, attaches one end and gives the
    other to the test, which plays the client. */

#include "tests.h"

#include "backend/backend.h"
#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "ws/ws.h"

#include "proto/wsframe.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Test backend                                                             */
/* ------------------------------------------------------------------------ */

/* One exchange through the test backend. */
struct conn {
    int status;
    char headers[1024];
    pf_socket_t client; /* After an upgrade */
    const char *extra;
    size_t extraLength;
};

static PF_ATOMIC(int) releases;

static void capture(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    size_t n = 0;

    c->status = ctx->status;
    c->headers[0] = '\0';
    VECFOREACH(ctx->resHeaders, h) {
        n += (size_t)snprintf(
            c->headers + n,
            sizeof(c->headers) - n,
            "%.*s: %.*s\n",
            (int)pstrlen(&h->name),
            pstrbuf(&h->name),
            (int)pstrlen(&h->value),
            pstrbuf(&h->value)
        );
        if (n >= sizeof(c->headers))
            break;
    }
}

static int tb_send(pstrhttp_ctx_t *ctx) {
    capture(ctx);
    pstrhttp__exchange_done(ctx);
    return 0;
}

static void tb_release(void *data) {
    pf_socket_close((pf_socket_t)(intptr_t)data);
    PF_ATOMIC_FETCH_ADD(&releases, 1);
}

static int tb_upgrade(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    pf_socket_t s[2];

    capture(ctx);
    if (pf_socketpair(s, AF_UNIX, SOCK_STREAM, 0) != 0) {
        pstrhttp__exchange_done(ctx);
        return EIO;
    }
    c->client = s[1];
    pstrhttp__ws_attach(
        ctx, s[0], c->extra, c->extraLength, tb_release, (void *)(intptr_t)s[0]
    );
    return 0;
}

static int tb_ctx(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return 0;
}

static void tb_ctx_void(pstrhttp_ctx_t *ctx) { (void)ctx; }

static const struct pstrhttp__backend test_backend = {
    .name = "test",
    .caps = PSTRHTTP__CAP_WS,
    .send = tb_send,
    .park = tb_ctx,
    .unpark = tb_ctx_void,
    .kick = tb_ctx_void,
    .upgrade = tb_upgrade,
};

#define KEY "dGhlIHNhbXBsZSBub25jZQ=="

/* Runs a request; `extra` headers are "Name: value" pairs, NULL ended. */
static void request(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const char *const *headers,
    struct conn *c
) {
    pstring_t names[16], values[16];
    struct pstrhttp__request q = { 0 };
    pstrhttp_ctx_t *ctx;
    size_t n = 0;

    for (; headers && headers[2 * n]; n++) {
        pstrwrap(&names[n], (char *)headers[2 * n], 0, 0);
        pstrwrap(&values[n], (char *)headers[2 * n + 1], 0, 0);
    }
    pstrwrap(&q.method, (char *)method, 0, 0);
    pstrwrap(&q.target, (char *)url, 0, 0);
    pstrwrap(&q.remoteAddr, "127.0.0.1", 0, 0);
    q.headerNames = names;
    q.headerValues = values;
    q.headerCount = n;

    c->status = 0;
    c->client = PF_SOCKET_INVALID;
    ctx = pstrhttp__exchange_begin(srv, &test_backend, c, &q);
    PF_ASSERT_ALWAYS(ctx != NULL);
    if (pstrhttp__exchange_run(ctx) == PSTRHTTP__RUN_BODY) {
        /* Bodies are five bytes here. */
        if (!pstrhttp__exchange_body(ctx, "12345", 5))
            pstrhttp__exchange_body(ctx, NULL, 0);
        PF_ASSERT_ALWAYS_EQ(pstrhttp__exchange_run(ctx), PSTRHTTP__RUN_OK);
    }
}

static const char *const handshake[] = {
    "Upgrade",
    "websocket",
    "Connection",
    "keep-alive, Upgrade",
    "Sec-WebSocket-Version",
    "13",
    "Sec-WebSocket-Key",
    KEY,
    NULL,
};

/* Upgrades `url`; returns the client socket. */
static pf_socket_t connect_ws(pstrhttp_t *srv, const char *url) {
    struct conn c = { 0 };

    request(srv, "GET", url, handshake, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 101);
    PF_ASSERT_ALWAYS(c.client != PF_SOCKET_INVALID);
    return c.client;
}

/* ------------------------------------------------------------------------ */
/* Client                                                                   */
/* ------------------------------------------------------------------------ */

static void client_frame(
    pf_socket_t s, unsigned b0, const char *payload, size_t length
) {
    static const unsigned char mask[4] = { 0x12, 0x34, 0x56, 0x78 };
    unsigned char buf[256 + 14];
    size_t n = pstrhttp__wsf_header(buf, 0, length);

    PF_ASSERT_ALWAYS(length <= 256);
    buf[0] = (unsigned char)b0;
    buf[1] |= 0x80;
    memcpy(buf + n, mask, 4);
    n += 4;
    for (size_t i = 0; i < length; i++)
        buf[n++] = (unsigned char)(payload[i] ^ mask[i & 3]);
    PF_ASSERT_ALWAYS_EQ(pf_send(s, buf, n, MSG_NOSIGNAL), (pf_ssize_t)n);
}

static void client_text(pf_socket_t s, const char *text) {
    client_frame(s, 0x81, text, strlen(text));
}

static void client_close(pf_socket_t s, int code, const char *reason) {
    char p[128];
    size_t n = strlen(reason);

    p[0] = (char)(code >> 8);
    p[1] = (char)code;
    memcpy(p + 2, reason, n);
    client_frame(s, 0x88, p, n + 2);
}

/* Reads exactly `n` bytes within `ms`. Returns false on EOF or timeout. */
static bool read_exact(pf_socket_t s, void *buf, size_t n, int ms) {
    size_t got = 0;

    while (got < n) {
        pf_pollfd_t p = { .fd = s, .events = POLLIN };
        struct timespec deadline;
        pf_ssize_t r;

        pf_deadline_ns(&deadline, (int64_t)ms * 1000000);
        if (pf_poll(&p, 1, &deadline) <= 0)
            return false;
        r = pf_recv(s, (char *)buf + got, n - got, 0);
        if (r <= 0)
            return false;
        got += (size_t)r;
    }
    return true;
}

struct sframe {
    int opcode;
    bool fin;
    size_t length;
    char data[1 << 17];
};

/* Reads one server frame (unmasked). */
static bool read_frame(pf_socket_t s, struct sframe *f, int ms) {
    unsigned char h[10];
    uint64_t length;

    if (!read_exact(s, h, 2, ms))
        return false;
    PF_ASSERT_ALWAYS_EQ(h[1] & 0x80, 0); /* Servers don't mask */
    f->opcode = h[0] & 0x0F;
    f->fin = (h[0] & 0x80) != 0;
    length = h[1] & 0x7F;
    if (length == 126) {
        PF_ASSERT_ALWAYS(read_exact(s, h + 2, 2, ms));
        length = ((uint64_t)h[2] << 8) | h[3];
    } else if (length == 127) {
        PF_ASSERT_ALWAYS(read_exact(s, h + 2, 8, ms));
        length = 0;
        for (int i = 0; i < 8; i++)
            length = (length << 8) | h[2 + i];
    }
    PF_ASSERT_ALWAYS(length < sizeof(f->data));
    f->length = (size_t)length;
    return read_exact(s, f->data, f->length, ms);
}

static bool expect_frame(
    pf_socket_t s, int opcode, const char *data, size_t length
) {
    static struct sframe f;

    if (!read_frame(s, &f, 2000)) {
        pf_test_log("no frame, expected opcode %d", opcode);
        return false;
    }
    if (f.opcode != opcode || f.length != length
        || memcmp(f.data, data, length) != 0) {
        pf_test_log(
            "frame %d \"%.*s\", expected %d \"%.*s\"",
            f.opcode,
            (int)f.length,
            f.data,
            opcode,
            (int)length,
            data
        );
        return false;
    }
    return true;
}

static bool expect_text(pf_socket_t s, const char *text) {
    return expect_frame(s, PSTRHTTP__WS_TEXT, text, strlen(text));
}

/* Expects a close frame with `code` (0: empty). */
static bool expect_close(pf_socket_t s, int code) {
    char p[2] = { (char)(code >> 8), (char)code };
    return expect_frame(s, PSTRHTTP__WS_CLOSE, p, code ? 2 : 0);
}

/* The server closed the socket. */
static bool expect_eof(pf_socket_t s) {
    char c;
    return !read_exact(s, &c, 1, 2000);
}

/* ------------------------------------------------------------------------ */
/* Application                                                              */
/* ------------------------------------------------------------------------ */

PSTRHTTP_KEY(static, NODE_KEY, "node");
PSTRHTTP_KEY(static, USER_KEY, "user");

/* What the callbacks saw, for the test thread. */
static struct {
    pf_mtx_t lock;
    pf_cnd_t cond;
    pstrhttp_ws_t *ws;
    int opens, closes;
    int closeCode;
    char closeReason[128];
    char log[1024];
    bool refuse;
} app;

static void app_reset(void) {
    pf_mtx_lock(&app.lock);
    app.ws = NULL;
    app.opens = app.closes = 0;
    app.closeCode = 0;
    app.closeReason[0] = app.log[0] = '\0';
    app.refuse = false;
    pf_mtx_unlock(&app.lock);
    PF_ATOMIC_STORE(&releases, 0);
}

static void app_log(const char *fmt, const char *a, size_t n) {
    size_t used = strlen(app.log);
    snprintf(app.log + used, sizeof(app.log) - used, fmt, (int)n, a);
}

static int ws_open(pstrhttp_ws_t *ws, pstrhttp_ctx_t *ctx) {
    const char *user = pstrhttp_get(ctx, &USER_KEY);

    pstrhttp_ws_set_data(ws, (void *)"data");
    pf_mtx_lock(&app.lock);
    app.ws = ws;
    app.opens++;
    app_log("open:%.*s|", user ? user : "-", user ? strlen(user) : 1);
    pf_cnd_broadcast(&app.cond);
    pf_mtx_unlock(&app.lock);

    if (app.refuse)
        return EPERM;
    return pstrhttp_ws_send(ws, PSTRHTTP_WS_TEXT, "welcome", 7);
}

static int ws_message(
    pstrhttp_ws_t *ws, enum pstrhttp_ws_type type, const char *data, size_t n
) {
    pf_mtx_lock(&app.lock);
    app_log(type == PSTRHTTP_WS_TEXT ? "text:%.*s|" : "bin:%.*s|", data, n);
    pf_mtx_unlock(&app.lock);

    if (n == 5 && memcmp(data, "quiet", 5) == 0)
        return 0;
    if (n == 4 && memcmp(data, "fail", 4) == 0)
        return EIO;
    if (n == 4 && memcmp(data, "info", 4) == 0) {
        char info[64];

        snprintf(
            info,
            sizeof(info),
            "%s %s",
            (const char *)pstrhttp_ws_get(ws, &NODE_KEY),
            (const char *)pstrhttp_ws_data(ws)
        );
        return pstrhttp_ws_send(ws, PSTRHTTP_WS_TEXT, info, strlen(info));
    }
    /* Echo. */
    return pstrhttp_ws_send(ws, type, data, n);
}

static void ws_closed(pstrhttp_ws_t *ws, int code, const pstring_t *reason) {
    (void)ws;
    pf_mtx_lock(&app.lock);
    app.closes++;
    app.closeCode = code;
    snprintf(
        app.closeReason,
        sizeof(app.closeReason),
        "%.*s",
        (int)pstrlen(reason),
        pstrbuf(reason)
    );
    pf_cnd_broadcast(&app.cond);
    pf_mtx_unlock(&app.lock);
}

static const struct pstrhttp_ws_vt vt = {
    .open = ws_open,
    .message = ws_message,
    .close = ws_closed,
};

/* Waits until `count` close callbacks ran. */
static bool wait_closes(int count) {
    bool ok;

    pf_mtx_lock(&app.lock);
    for (int i = 0; i < 200 && app.closes < count; i++) {
        struct timespec deadline;
        pf_deadline_ns(&deadline, 10000000);
        pf_cnd_timedwait(&app.cond, &app.lock, &deadline);
    }
    ok = app.closes == count;
    pf_mtx_unlock(&app.lock);
    if (!ok)
        pf_test_log("%d close callbacks, expected %d", app.closes, count);
    return ok;
}

static bool closed_with(int code, const char *reason) {
    bool ok;

    pf_mtx_lock(&app.lock);
    ok = app.closeCode == code && strcmp(app.closeReason, reason) == 0;
    if (!ok)
        pf_test_log(
            "closed with %d \"%s\", expected %d \"%s\"",
            app.closeCode,
            app.closeReason,
            code,
            reason
        );
    pf_mtx_unlock(&app.lock);
    return ok;
}

static bool log_is(const char *want) {
    bool ok;

    pf_mtx_lock(&app.lock);
    ok = strcmp(app.log, want) == 0;
    if (!ok)
        pf_test_log("log \"%s\", expected \"%s\"", app.log, want);
    pf_mtx_unlock(&app.lock);
    return ok;
}

static int set_user(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Sec-WebSocket-Protocol", "chat");
    return pstrhttp_ctx_set(ctx, &USER_KEY, "ana") ? -ENOMEM : PSTRHTTP_NEXT;
}

static int replace_101(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 403, NULL, "no", 2);
}

static int text(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

static int init(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_set(root, &NODE_KEY, "root", NULL);
    g = pstrhttp_group(root, "/chat");
    pstrhttp_set(g, &NODE_KEY, "chat", NULL);
    pstrhttp_use(g, PSTRHTTP_PHASE_BEFORE, set_user);
    pstrhttp_ws(g, "", &vt);
    pstrhttp_route(g, PSTRHTTP_POST, "", text);

    pstrhttp_use(
        pstrhttp_ws(root, "/replaced", &vt), PSTRHTTP_PHASE_AFTER, replace_101
    );
    return 0;
}

static pstrhttp_t *build(size_t maxMessage, unsigned idleMs) {
    struct pstrhttp_opt opt = { .init = init };
    pstrhttp_t *srv = NULL;

    opt.limits.maxWsMessage = maxMessage;
    opt.limits.idleTimeoutMs = idleMs;
    app_reset();
    PF_ASSERT_ALWAYS_EQ(pstrhttp__build(&opt, &srv), 0);
    return srv;
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static int test_handshake(int seed, int i) {
    static const char *const noUpgrade[] = { "Connection", "Upgrade", NULL };
    static const char *const version8[] = {
        "Upgrade",
        "websocket",
        "Connection",
        "Upgrade",
        "Sec-WebSocket-Version",
        "8",
        "Sec-WebSocket-Key",
        KEY,
        NULL,
    };
    static const char *const badKey[] = {
        "Upgrade",
        "WebSocket",
        "Connection",
        "Upgrade",
        "Sec-WebSocket-Version",
        "13",
        "Sec-WebSocket-Key",
        "short",
        NULL,
    };
    static const char *const noConnection[] = {
        "Upgrade", "websocket",         "Sec-WebSocket-Version",
        "13",      "Sec-WebSocket-Key", KEY,
        NULL,
    };
    static const char *const withBody[] = {
        "Upgrade",
        "websocket",
        "Connection",
        "Upgrade",
        "Sec-WebSocket-Version",
        "13",
        "Sec-WebSocket-Key",
        KEY,
        "Content-Length",
        "5",
        NULL,
    };
    pstrhttp_t *srv = build(0, 0);
    struct conn c = { 0 };
    (void)seed, (void)i;

    request(srv, "GET", "/chat", noUpgrade, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 426);
    PF_ASSERT_ALWAYS(strstr(c.headers, "Upgrade: websocket\n") != NULL);
    PF_ASSERT_ALWAYS(strstr(c.headers, "Sec-WebSocket-Version: 13\n") != NULL);

    request(srv, "GET", "/chat", version8, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 426);
    request(srv, "GET", "/chat", badKey, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 400);
    request(srv, "GET", "/chat", noConnection, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 400);
    request(srv, "HEAD", "/chat", handshake, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 400);
    PF_ASSERT_ALWAYS_EQ(c.client, PF_SOCKET_INVALID);

    /* A body can't come with a handshake. */
    request(srv, "GET", "/chat", withBody, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 400);

    /* Other methods go to other routes of the path. */
    request(srv, "POST", "/chat", NULL, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 200);

    /* The 101: the accept key, hooks' headers, no Content-Type. */
    request(srv, "GET", "/chat", handshake, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 101);
    PF_ASSERT_ALWAYS(
        strstr(
            c.headers, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\n"
        )
        != NULL
    );
    PF_ASSERT_ALWAYS(strstr(c.headers, "Upgrade: websocket\n") != NULL);
    PF_ASSERT_ALWAYS(strstr(c.headers, "Connection: Upgrade\n") != NULL);
    PF_ASSERT_ALWAYS(
        strstr(c.headers, "Sec-WebSocket-Protocol: chat\n") != NULL
    );
    PF_ASSERT_ALWAYS_NULL(strstr(c.headers, "Content-Type"));
    pf_socket_close(c.client);

    /* An AFTER hook replaced the 101: no upgrade. */
    request(srv, "GET", "/replaced", handshake, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 403);
    PF_ASSERT_ALWAYS_EQ(c.client, PF_SOCKET_INVALID);

    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_ABNORMAL, ""));
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_dispatch_501(int seed, int i) {
    static const struct pstrhttp_header h[] = {
        { "Upgrade", "websocket" },
        { "Connection", "Upgrade" },
        { "Sec-WebSocket-Version", "13" },
        { "Sec-WebSocket-Key", KEY },
    };
    struct pstrhttp_request req = { .url = "/chat",
                                    .headers = h,
                                    .headerCount = 4 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = build(0, 0);
    (void)seed, (void)i;

    /* `pstrhttp_dispatch` can't upgrade. */
    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 501);
    pstrhttp_response_free(&res);
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_messages(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    pf_socket_t s;
    char big[300];
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));

    client_text(s, "hello");
    PF_ASSERT_ALWAYS(expect_text(s, "hello"));
    client_frame(s, 0x82, "abc", 3);
    PF_ASSERT_ALWAYS(expect_frame(s, PSTRHTTP__WS_BINARY, "abc", 3));

    /* Fragments, with a ping in between. */
    client_frame(s, 0x01, "frag", 4);
    client_frame(s, 0x89, "p", 1);
    client_frame(s, 0x80, "ment", 4);
    PF_ASSERT_ALWAYS(expect_frame(s, PSTRHTTP__WS_PONG, "p", 1));
    PF_ASSERT_ALWAYS(expect_text(s, "fragment"));

    /* A 16-bit length both ways; values and user data. */
    memset(big, 'b', sizeof(big));
    client_frame(s, 0x82, big, 256);
    PF_ASSERT_ALWAYS(expect_frame(s, PSTRHTTP__WS_BINARY, big, 256));
    client_text(s, "info");
    PF_ASSERT_ALWAYS(expect_text(s, "chat data"));

    /* The client closes: the server echoes the code and closes. */
    client_close(s, 1000, "bye");
    PF_ASSERT_ALWAYS(expect_close(s, 1000));
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(1000, "bye"));
    {
        char want[512];

        snprintf(
            want,
            sizeof(want),
            "open:ana|text:hello|bin:abc|text:fragment|bin:%.256s|text:info|",
            big
        );
        PF_ASSERT_ALWAYS(log_is(want));
    }
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&releases), 1);

    pf_socket_close(s);
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_extra_bytes(int seed, int i) {
    static const unsigned char frame[] = { 0x81, 0x82, 0, 0, 0, 0, 'h', 'i' };
    pstrhttp_t *srv = build(0, 0);
    struct conn c = { .extra = (const char *)frame, .extraLength = 8 };
    (void)seed, (void)i;

    /* A frame read with the request is fed after `open`. */
    request(srv, "GET", "/chat", handshake, &c);
    PF_ASSERT_ALWAYS_EQ(c.status, 101);
    PF_ASSERT_ALWAYS(expect_text(c.client, "welcome"));
    PF_ASSERT_ALWAYS(expect_text(c.client, "hi"));

    pf_socket_close(c.client);
    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_ABNORMAL, ""));
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_protocol_errors(int seed, int i) {
    pstrhttp_t *srv = build(16, 0);
    pf_socket_t s;
    unsigned char unmasked[] = { 0x81, 0x01, 'x' };
    (void)seed, (void)i;

    /* Unmasked frame: 1002, then the socket closes at once. */
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    pf_send(s, unmasked, sizeof(unmasked), MSG_NOSIGNAL);
    PF_ASSERT_ALWAYS(expect_close(s, PSTRHTTP__WS_PROTOCOL));
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_PROTOCOL, ""));
    pf_socket_close(s);

    /* Over `maxWsMessage`: 1009. */
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    client_text(s, "seventeen bytes!!");
    PF_ASSERT_ALWAYS(expect_close(s, PSTRHTTP__WS_TOO_BIG));
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(2));
    pf_socket_close(s);

    /* Invalid UTF-8: 1007. */
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    client_frame(s, 0x81, "\xC0\xAF", 2);
    PF_ASSERT_ALWAYS(expect_close(s, PSTRHTTP__WS_INVALID_DATA));
    PF_ASSERT_ALWAYS(wait_closes(3));
    pf_socket_close(s);

    /* The message callback fails: 1011, then the client answers. */
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    client_text(s, "fail");
    PF_ASSERT_ALWAYS(expect_close(s, PSTRHTTP__WS_INTERNAL));
    client_close(s, PSTRHTTP__WS_INTERNAL, "");
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(4));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_INTERNAL, ""));
    pf_socket_close(s);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_server_close(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    pstrhttp_ws_t *ws;
    pf_socket_t s;
    char reason[200];
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    pf_mtx_lock(&app.lock);
    ws = app.ws;
    pf_mtx_unlock(&app.lock);

    /* From this thread; sends fail once the close is queued. Invalid
       codes become 1000. */
    pstrhttp_ws_close(ws, 4000, "done");
    PF_ASSERT_ALWAYS_EQ(pstrhttp_ws_send(ws, PSTRHTTP_WS_TEXT, "x", 1), EPIPE);
    pstrhttp_ws_close(ws, 4001, "twice"); /* Ignored */
    PF_ASSERT_ALWAYS(expect_frame(
        s,
        PSTRHTTP__WS_CLOSE,
        "\x0F\xA0"
        "done",
        6
    ));

    /* Messages after the server's close are dropped; the peer's close
       ends it. */
    client_text(s, "late");
    client_close(s, 4000, "");
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(4000, ""));
    PF_ASSERT_ALWAYS(log_is("open:ana|"));
    pf_socket_close(s);

    /* A long reason is cut at a character boundary; a reserved code
       becomes 1000. */
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    pf_mtx_lock(&app.lock);
    ws = app.ws;
    pf_mtx_unlock(&app.lock);
    memset(reason, 'r', sizeof(reason));
    memcpy(reason + 122, "\xC3\xA9", 2); /* é spans bytes 122-123: cut */
    reason[199] = '\0';
    pstrhttp_ws_close(ws, 1005, reason);
    {
        static struct sframe f;

        PF_ASSERT_ALWAYS(read_frame(s, &f, 2000));
        PF_ASSERT_ALWAYS_EQ(f.opcode, PSTRHTTP__WS_CLOSE);
        PF_ASSERT_ALWAYS_EQ(f.length, 2 + 122);
        PF_ASSERT_ALWAYS_EQ((unsigned char)f.data[0], 0x03);
        PF_ASSERT_ALWAYS_EQ((unsigned char)f.data[1], 0xE8);
    }
    pf_socket_close(s);
    /* The peer left without a close frame: the user gets ours. */
    PF_ASSERT_ALWAYS(wait_closes(2));
    reason[122] = '\0';
    PF_ASSERT_ALWAYS(closed_with(1000, reason));

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_open_refused(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    pf_socket_t s;
    (void)seed, (void)i;

    app.refuse = true;
    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_close(s, 1008));
    client_close(s, 1008, "");
    PF_ASSERT_ALWAYS(expect_eof(s));

    /* No `close` callback for a refused connection. */
    pf_sleep_ns(50000000);
    pf_mtx_lock(&app.lock);
    PF_ASSERT_ALWAYS_EQ(app.closes, 0);
    pf_mtx_unlock(&app.lock);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&releases), 1);

    pf_socket_close(s);
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_idle_ping(int seed, int i) {
    pstrhttp_t *srv = build(0, 300);
    pf_socket_t s;
    uint64_t start;
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));

    /* A ping after half the idle time; the pong keeps it open. */
    start = pf_time_ns();
    PF_ASSERT_ALWAYS(expect_frame(s, PSTRHTTP__WS_PING, "", 0));
    PF_ASSERT_ALWAYS(pf_time_ns() - start >= 100000000u);
    client_frame(s, 0x8A, "", 0);
    PF_ASSERT_ALWAYS(expect_frame(s, PSTRHTTP__WS_PING, "", 0));

    /* No answer: dropped after the idle time. */
    PF_ASSERT_ALWAYS(expect_eof(s));
    PF_ASSERT_ALWAYS(wait_closes(1));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_ABNORMAL, ""));

    pf_socket_close(s);
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_send_limits(int seed, int i) {
    pstrhttp_t *srv = build(70000, 0);
    static char chunk[65536];
    static struct sframe f;
    pstrhttp_ws_t *ws;
    pf_socket_t s;
    int rc = 0, sent = 0;
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    pf_mtx_lock(&app.lock);
    ws = app.ws;
    pf_mtx_unlock(&app.lock);

    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_ws_send(ws, PSTRHTTP_WS_BINARY, chunk, 70001), EMSGSIZE
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_ws_send(ws, PSTRHTTP_WS_TEXT, "\xFF", 1), EINVAL
    );
    PF_ASSERT_ALWAYS_EQ(pstrhttp_ws_send(ws, 3, "x", 1), EINVAL);

    /* The client doesn't read: the queue fills up. */
    memset(chunk, 'q', sizeof(chunk));
    for (int k = 0; k < 200 && !rc; k++) {
        rc = pstrhttp_ws_send(ws, PSTRHTTP_WS_BINARY, chunk, sizeof(chunk));
        if (!rc)
            sent++;
    }
    PF_ASSERT_ALWAYS_EQ(rc, EAGAIN);
    /* 1 MiB with the frame headers, if nothing was taken out yet. */
    PF_ASSERT_ALWAYS(sent >= 15);

    /* Everything queued arrives, in order. */
    for (int k = 0; k < sent; k++) {
        PF_ASSERT_ALWAYS(read_frame(s, &f, 2000));
        PF_ASSERT_ALWAYS_EQ(f.length, sizeof(chunk));
    }
    PF_ASSERT_ALWAYS_EQ(pstrhttp_ws_send(ws, PSTRHTTP_WS_TEXT, "more", 4), 0);
    PF_ASSERT_ALWAYS(expect_text(s, "more"));

    pf_socket_close(s);
    PF_ASSERT_ALWAYS(wait_closes(1));
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_shutdown(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    pf_socket_t a, b, c;
    (void)seed, (void)i;

    a = connect_ws(srv, "/chat");
    b = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(a, "welcome"));
    PF_ASSERT_ALWAYS(expect_text(b, "welcome"));

    /* Going away: 1001 to everyone; `a` answers, `b` doesn't. */
    pstrhttp__ws_going_away(srv);
    PF_ASSERT_ALWAYS(expect_close(a, PSTRHTTP__WS_GOING_AWAY));
    PF_ASSERT_ALWAYS(expect_close(b, PSTRHTTP__WS_GOING_AWAY));
    client_close(a, PSTRHTTP__WS_GOING_AWAY, "");
    PF_ASSERT_ALWAYS(expect_eof(a));
    PF_ASSERT_ALWAYS(wait_closes(1));

    /* New connections are refused with 1001, without `open`. */
    c = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_close(c, PSTRHTTP__WS_GOING_AWAY));

    /* Abort: the rest close now. Freeing the server would too. */
    pstrhttp__ws_abort(srv);
    PF_ASSERT_ALWAYS(expect_eof(b));
    PF_ASSERT_ALWAYS(expect_eof(c));
    PF_ASSERT_ALWAYS(wait_closes(2));
    PF_ASSERT_ALWAYS(closed_with(PSTRHTTP__WS_GOING_AWAY, ""));
    pf_mtx_lock(&app.lock);
    PF_ASSERT_ALWAYS_EQ(app.opens, 2);
    pf_mtx_unlock(&app.lock);

    pf_socket_close(a);
    pf_socket_close(b);
    pf_socket_close(c);
    test_free(srv);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&releases), 3);
    return PF_TEST_PASS;
}

static int test_close_with_server(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    pf_socket_t s;
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    test_free(srv);

    /* Freeing the server closed the connection and told the user. */
    PF_ASSERT_ALWAYS_EQ(app.closes, 1);
    PF_ASSERT_ALWAYS_EQ(app.closeCode, PSTRHTTP__WS_GOING_AWAY);
    PF_ASSERT_ALWAYS(expect_eof(s));
    pf_socket_close(s);
    return PF_TEST_PASS;
}

/* Several threads send while the client reads. */
struct sender {
    pstrhttp_ws_t *ws;
    int sent;
};

static int sender_main(void *arg) {
    struct sender *sd = arg;
    char msg[32];

    for (int k = 0; k < 500; k++) {
        int rc;

        snprintf(msg, sizeof(msg), "m%d", k);
        do {
            rc = pstrhttp_ws_send(sd->ws, PSTRHTTP_WS_TEXT, msg, strlen(msg));
            if (rc == EAGAIN)
                pf_sleep_ns(100000);
        } while (rc == EAGAIN);
        if (rc)
            return rc;
        sd->sent++;
    }
    return 0;
}

static int test_threads(int seed, int i) {
    pstrhttp_t *srv = build(0, 0);
    static struct sframe f;
    struct sender sd[4];
    pf_thrd_t t[4];
    pstrhttp_ws_t *ws;
    pf_socket_t s;
    int got = 0;
    (void)seed, (void)i;

    s = connect_ws(srv, "/chat");
    PF_ASSERT_ALWAYS(expect_text(s, "welcome"));
    pf_mtx_lock(&app.lock);
    ws = app.ws;
    pf_mtx_unlock(&app.lock);

    for (int k = 0; k < 4; k++) {
        sd[k] = (struct sender) { ws, 0 };
        PF_ASSERT_ALWAYS_EQ(
            pf_thrd_create(&t[k], sender_main, &sd[k]), pf_thrd_success
        );
    }
    /* The client also talks, so the loop reads and writes at once. */
    for (int k = 0; k < 50; k++)
        client_text(s, "quiet");
    while (got < 4 * 500 && read_frame(s, &f, 2000)) {
        PF_ASSERT_ALWAYS_EQ(f.opcode, PSTRHTTP__WS_TEXT);
        got++;
    }
    for (int k = 0; k < 4; k++) {
        int rc;
        pf_thrd_join(t[k], &rc);
        PF_ASSERT_ALWAYS_EQ(rc, 0);
    }
    PF_ASSERT_ALWAYS_EQ(got, 4 * 500);

    client_close(s, 1000, "");
    PF_ASSERT_ALWAYS(expect_close(s, 1000));
    PF_ASSERT_ALWAYS(wait_closes(1));
    pf_socket_close(s);
    test_free(srv);
    return PF_TEST_PASS;
}

static void setup(void) {
    static bool done;

    if (!done) {
        pf_mtx_init(&app.lock, pf_mtx_plain);
        pf_cnd_init(&app.cond);
        done = true;
    }
}

/* The app state is set up by the first test that runs. */
#define T(fn, name) { fn##_entry, name }
#define ENTRY(fn)                            \
    static int fn##_entry(int seed, int i) { \
        setup();                             \
        return fn(seed, i);                  \
    }

ENTRY(test_handshake)
ENTRY(test_dispatch_501)
ENTRY(test_messages)
ENTRY(test_extra_bytes)
ENTRY(test_protocol_errors)
ENTRY(test_server_close)
ENTRY(test_open_refused)
ENTRY(test_idle_ping)
ENTRY(test_send_limits)
ENTRY(test_shutdown)
ENTRY(test_close_with_server)
ENTRY(test_threads)

/* clang-format off */
const pf_test_t ws_tests[] = {
    T(test_handshake, "handshake"),
    T(test_dispatch_501, "dispatch_501"),
    T(test_messages, "messages"),
    T(test_extra_bytes, "extra_bytes"),
    T(test_protocol_errors, "protocol_errors"),
    T(test_server_close, "server_close"),
    T(test_open_refused, "open_refused"),
    T(test_idle_ping, "idle_ping"),
    T(test_send_limits, "send_limits"),
    T(test_shutdown, "shutdown"),
    T(test_close_with_server, "close_with_server"),
    T(test_threads, "threads"),
    { 0 },
};
/* clang-format on */
