/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Streamed responses through `pstrhttp_dispatch`, which collects the
    stream: writes from the handler and from other threads, back-pressure,
    Server-Sent Events, and a stream replaced by an error. The network
    side is in microhttpd.c. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/threads.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void sleep_ms(long ms) {
    pf_thrd_sleep(
        &(struct timespec) { ms / 1000, (ms % 1000) * 1000000 }, NULL
    );
}

/* ------------------------------------------------------------------------ */
/* App                                                                      */
/* ------------------------------------------------------------------------ */

/* Shared with the writer threads of a test. */
static struct {
    PF_ATOMIC(pstrhttp_stream_t *) stream;
    pstrhttp_ctx_t *ctx;
    PF_ATOMIC(int) notified;
    PF_ATOMIC(int) aborted; /** `pstrhttp_aborted` seen in the callback */
    int writeError;         /** First write error in the handler */
} st;

static void reset(void) {
    PF_ATOMIC_STORE(&st.stream, NULL);
    st.ctx = NULL;
    PF_ATOMIC_STORE(&st.notified, 0);
    PF_ATOMIC_STORE(&st.aborted, 0);
    st.writeError = 0;
}

static void on_notify(pstrhttp_stream_t *s, void *user) {
    pstrhttp_ctx_t *ctx = user;
    (void)s;

    if (pstrhttp_aborted(ctx))
        PF_ATOMIC_STORE(&st.aborted, 1);
    PF_ATOMIC_FETCH_ADD(&st.notified, 1);
}

/* Writes and ends in the handler. */
static int inline_stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    pstrhttp_status(ctx, 201);
    pstrhttp_set_header(ctx, "X-Kind", "stream");
    if (pstrhttp_stream(ctx) != s || pstrhttp_stream_write(s, "one,", 4)
        || pstrhttp_stream_write(s, "two", 3)
        || pstrhttp_stream_write(s, NULL, 0))
        st.writeError = EINVAL;
    pstrhttp_stream_end(s);
    return PSTRHTTP_END;
}

/* Leaves the stream to another thread. */
static int handoff(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    st.ctx = ctx;
    pstrhttp_stream_notify(s, on_notify, ctx);
    PF_ATOMIC_STORE(&st.stream, s);
    return PSTRHTTP_END;
}

/* Fills the queue during the handler. */
static int overfill(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);
    static char big[(1 << 20) + 1];
    bool ok;

    if (!s)
        return -errno;

    /* An empty queue takes anything; then it is full. The response
       replaces the stream. */
    ok = pstrhttp_stream_write(s, big, sizeof(big)) == 0
        && pstrhttp_stream_write(s, "x", 1) == EAGAIN;
    pstrhttp_stream_end(s);
    return ok ? pstrhttp_send(ctx, 200, NULL, "ok", 2) : -EIO;
}

static int many_small(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);
    int n = 0, rc;

    if (!s)
        return -errno;
    pstrhttp_stream_notify(s, on_notify, ctx);
    while ((rc = pstrhttp_stream_write(s, "a", 1)) == 0)
        n++;
    st.writeError = rc;
    pstrhttp_stream_end(s);
    pstrhttp_set_header(ctx, "X-Count", n == 64 ? "64" : "other");
    return PSTRHTTP_END;
}

/* Streams, then fails: the error response replaces the stream. */
static int stream_then_throw(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    pstrhttp_stream_write(s, "lost", 4);
    st.ctx = ctx;
    pstrhttp_stream_notify(s, on_notify, ctx);
    PF_ATOMIC_STORE(&st.stream, s);
    return pstrhttp_throw(ctx, 418, "teapot");
}

static int events(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);
    int rc = 0;

    if (!s)
        return -errno;
    pstrhttp_set_header(ctx, "Content-Type", "text/event-stream");
    if (pstrhttp_stream_event(s, "tick", "1", "hello")
        || pstrhttp_stream_event(s, NULL, NULL, "a\nb\r\nc\rd")
        || pstrhttp_stream_event(s, NULL, NULL, "")
        || pstrhttp_stream_event(s, "a\nb", NULL, "x") != EINVAL
        || pstrhttp_stream_event(s, NULL, "1\r", "x") != EINVAL
        || pstrhttp_stream_event(s, NULL, NULL, NULL) != EINVAL)
        rc = EIO;
    pstrhttp_stream_end(s);
    return rc ? -rc : PSTRHTTP_END;
}

static int init_app(pstrhttp_node_t *root, void *user) {
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/inline", inline_stream);
    pstrhttp_route(root, PSTRHTTP_GET, "/handoff", handoff);
    pstrhttp_route(root, PSTRHTTP_GET, "/overfill", overfill);
    pstrhttp_route(root, PSTRHTTP_GET, "/small", many_small);
    pstrhttp_route(root, PSTRHTTP_GET, "/throw", stream_then_throw);
    pstrhttp_route(root, PSTRHTTP_GET, "/events", events);
    return 0;
}

static pstrhttp_t *build(unsigned workers) {
    struct pstrhttp_opt opt = { .init = init_app, .workers = workers };
    pstrhttp_t *srv = NULL;

    return pstrhttp__build(&opt, &srv) ? NULL : srv;
}

/* ------------------------------------------------------------------------ */
/* Writer thread                                                            */
/* ------------------------------------------------------------------------ */

#define WRITES 2000
#define WRITE_SIZE 3000

/* Byte `k` of the whole stream. */
static char pattern(size_t k) { return (char)('a' + (k * 7 + k / 13) % 26); }

static PF_ATOMIC(int) full; /** The writer saw EAGAIN */

/* Waits for the handler's stream, then writes WRITES * WRITE_SIZE bytes,
   waiting for room on EAGAIN, and ends it. */
static int writer(void *arg) {
    pstrhttp_stream_t *s = NULL;
    char chunk[WRITE_SIZE];
    size_t pos = 0;
    (void)arg;

    for (int i = 0; i < 5000 && !s; i++) {
        s = PF_ATOMIC_EXCHANGE(&st.stream, NULL);
        if (!s)
            sleep_ms(1);
    }
    if (!s)
        return 1;

    for (int w = 0; w < WRITES; w++) {
        int rc;

        for (size_t k = 0; k < WRITE_SIZE; k++)
            chunk[k] = pattern(pos + k);
        while ((rc = pstrhttp_stream_write(s, chunk, WRITE_SIZE)) == EAGAIN) {
            PF_ATOMIC_STORE(&full, 1);
            pf_thrd_yield();
        }
        if (rc) {
            pstrhttp_stream_end(s);
            return 2;
        }
        pos += WRITE_SIZE;
    }
    pstrhttp_stream_end(s);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static int test_inline(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    reset();
    srv = build(0);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/inline", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(st.writeError, 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, "one,two"));
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-Kind"), "stream");
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "7");
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "HEAD", "/inline", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, ""));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/events", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(
        &res,
        "event: tick\nid: 1\ndata: hello\n\n"
        "data: a\ndata: b\ndata: c\ndata: d\n\n"
        "data: \n\n"
    ));
    pstrhttp_response_free(&res);

    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_stream(NULL));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(NULL, "x", 1), EINVAL);
    pstrhttp_stream_end(NULL);
    pstrhttp_stream_notify(NULL, NULL, NULL);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_back_pressure(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    reset();
    srv = build(0);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* Nothing drains during the handler. */
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/overfill", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "ok"));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/small", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(st.writeError, EAGAIN);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-Count"), "64");
    PF_ASSERT_ALWAYS_EQ(pstrlen(&res.body), 64);
    /* Room after EAGAIN, once the queue was drained. */
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.notified), 1);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 0);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

/* A writer thread produces far more than the queue holds. */
static int threaded(unsigned workers) {
    struct pstrhttp_response res;
    pf_thrd_t thread;
    pstrhttp_t *srv;
    int result = -1;

    reset();
    PF_ATOMIC_STORE(&full, 0);
    srv = build(workers);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(pf_thrd_create(&thread, writer, NULL), pf_thrd_success);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/handoff", NULL, &res), 0);
    pf_thrd_join(thread, &result);
    PF_ASSERT_ALWAYS_EQ(result, 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_EQ(pstrlen(&res.body), (size_t)WRITES * WRITE_SIZE);
    for (size_t k = 0; k < pstrlen(&res.body); k++) {
        if (pstrbuf(&res.body)[k] != pattern(k))
            PF_ASSERT_ALWAYS(!"stream data out of order");
    }
    /* Room after EAGAIN is announced. */
    if (PF_ATOMIC_LOAD(&full))
        PF_ASSERT_ALWAYS(PF_ATOMIC_LOAD(&st.notified) > 0);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 0);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_threaded(int seed, int i) {
    (void)seed, (void)i;
    return threaded(0);
}

static int test_threaded_workers(int seed, int i) {
    (void)seed, (void)i;
    return threaded(2);
}

static int end_later(void *arg) {
    pstrhttp_stream_t *s = arg;

    sleep_ms(50);
    pstrhttp_stream_end(s);
    return 0;
}

static int test_replaced(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_stream_t *s;
    pf_thrd_t thread;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    reset();
    srv = build(0);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/throw", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 418);
    PF_ASSERT_ALWAYS(test_body_is(&res, "teapot"));
    pstrhttp_response_free(&res);

    /* The stream was cut short, but stays valid until its end. */
    s = PF_ATOMIC_LOAD(&st.stream);
    PF_ASSERT_ALWAYS_NOT_NULL(s);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.notified), 1);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&st.aborted), 1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_write(s, "x", 1), EPIPE);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_stream_event(s, NULL, NULL, "x"), EPIPE);
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_stream(st.ctx));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);

    /* Freeing the server waits for the end. */
    PF_ASSERT_ALWAYS_EQ(pf_thrd_create(&thread, end_later, s), pf_thrd_success);
    test_free(srv);
    pf_thrd_join(thread, NULL);
    return PF_TEST_PASS;
}

const pf_test_t stream_tests[] = {
    { test_inline, "inline" },
    { test_back_pressure, "back_pressure" },
    { test_threaded, "threaded" },
    { test_threaded_workers, "threaded_workers" },
    { test_replaced, "replaced" },
    { 0 },
};
