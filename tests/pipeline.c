/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Pipeline order, errors, bodies and suspension, through dispatch. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/threads.h>
#include <errno.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/* Hooks append a token to a trace attached to the root as a value. */
PSTRHTTP_KEY(static, TRACE, "trace");

struct trace {
    char text[256];
};

static void mark(pstrhttp_ctx_t *ctx, const char *token) {
    struct trace *t = pstrhttp_get(ctx, &TRACE);
    size_t used = strlen(t->text);

    snprintf(
        t->text + used, sizeof(t->text) - used, "%s%s", used ? " " : "", token
    );
}

#define HOOK(m_name, m_token, m_result)      \
    static int m_name(pstrhttp_ctx_t *ctx) { \
        mark(ctx, m_token);                  \
        return m_result;                     \
    }

HOOK(root_before, "rb", PSTRHTTP_NEXT)
HOOK(root_after, "ra", PSTRHTTP_NEXT)
HOOK(root_error, "re", PSTRHTTP_NEXT)
HOOK(group_before, "gb", PSTRHTTP_NEXT)
HOOK(group_after, "ga", PSTRHTTP_NEXT)
HOOK(group_error, "ge", PSTRHTTP_NEXT)
HOOK(route_before, "b", PSTRHTTP_NEXT)
HOOK(route_after, "a", PSTRHTTP_NEXT)
HOOK(route_error, "e", PSTRHTTP_NEXT)

static int handler_ok(pstrhttp_ctx_t *ctx) {
    mark(ctx, "h");
    return pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

static int handler_throw(pstrhttp_ctx_t *ctx) {
    mark(ctx, "h");
    return pstrhttp_throw(ctx, 409, "taken: %d", 7);
}

static int handler_errno(pstrhttp_ctx_t *ctx) {
    mark(ctx, "h");
    return -ENOENT;
}

static int handler_bad_result(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return 42;
}

static int handler_pending_no_suspend(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return PSTRHTTP_PENDING;
}

static int group_before_end(pstrhttp_ctx_t *ctx) {
    mark(ctx, "gb!");
    return pstrhttp_send(ctx, 204, NULL, NULL, 0);
}

static int group_before_throw(pstrhttp_ctx_t *ctx) {
    mark(ctx, "gb!");
    return pstrhttp_throw(ctx, 401, "no");
}

static int group_error_handles(pstrhttp_ctx_t *ctx) {
    const pstring_t *message;
    int status = pstrhttp_error(ctx, &message, NULL);
    char text[64];

    mark(ctx, "ge!");
    snprintf(
        text,
        sizeof(text),
        "%d %.*s",
        status,
        message ? (int)pstrlen(message) : 0,
        message ? pstrbuf(message) : ""
    );
    pstrhttp_send(ctx, status, "text/x-custom", text, strlen(text));
    return PSTRHTTP_END;
}

static int route_after_throw(pstrhttp_ctx_t *ctx) {
    mark(ctx, "a!");
    return pstrhttp_throw(ctx, 502, "after");
}

/* A tree with hooks on three levels:
       root (rb ra re)
         /g (gb ga ge)
           /ok      b a e -> handler_ok
           /throw   b a e -> handler_throw
           /errno         -> handler_errno
           ...
*/
struct setup {
    struct trace trace;
    pstrhttp_fn *groupBefore;
    pstrhttp_fn *groupError;
    pstrhttp_fn *routeAfter;
};

static int init_tree(pstrhttp_node_t *root, void *user) {
    struct setup *s = user;
    pstrhttp_node_t *g;

    pstrhttp_set(root, &TRACE, &s->trace, NULL);
    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, root_before);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, root_after);
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, root_error);

    g = pstrhttp_group(root, "/g");
    pstrhttp_use(
        g, PSTRHTTP_PHASE_BEFORE, s->groupBefore ? s->groupBefore : group_before
    );
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, group_after);
    pstrhttp_use(
        g, PSTRHTTP_PHASE_ERROR, s->groupError ? s->groupError : group_error
    );

    const struct pstrhttp_route_def defs[] = {
        { PSTRHTTP_GET, "/ok", handler_ok, NULL },
        { PSTRHTTP_GET, "/throw", handler_throw, NULL },
        { PSTRHTTP_GET, "/errno", handler_errno, NULL },
        { PSTRHTTP_GET, "/bad", handler_bad_result, NULL },
        { PSTRHTTP_GET, "/pending", handler_pending_no_suspend, NULL },
        { PSTRHTTP_POST, "/ok", handler_ok, NULL },
        { 0 },
    };
    pstrhttp_routes(g, defs);

    /* Route hooks only on /g/ok and /g/throw. */
    for (size_t i = 0; i < 2; i++) {
        pstrhttp_node_t *r = pstrhttp_route(
            pstrhttp_group(g, i ? "/r/throw" : "/r/ok"),
            PSTRHTTP_GET,
            "",
            i ? handler_throw : handler_ok
        );
        pstrhttp_use(r, PSTRHTTP_PHASE_BEFORE, route_before);
        pstrhttp_use(
            r, PSTRHTTP_PHASE_AFTER, s->routeAfter ? s->routeAfter : route_after
        );
        pstrhttp_use(r, PSTRHTTP_PHASE_ERROR, route_error);
    }
    return 0;
}

static pstrhttp_t *setup(struct setup *s) {
    int error = 0;
    pstrhttp_t *srv = test_build(init_tree, s, NULL, &error);

    PF_ASSERT_ALWAYS_EQ(error, 0);
    return srv;
}

static int run(
    pstrhttp_t *srv,
    struct setup *s,
    const char *method,
    const char *url,
    struct pstrhttp_response *res
) {
    s->trace.text[0] = '\0';
    return test_request(srv, method, url, NULL, res);
}

#define TRACE_IS(s, expected)                                 \
    PF_ASSERT_ALWAYS(strcmp((s).trace.text, (expected)) == 0)

static int test_order(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "ok"));
    TRACE_IS(s, "rb gb b h a ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_throw(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/throw", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 409);
    PF_ASSERT_ALWAYS(test_body_is(&res, "taken: 7"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "text/plain; charset=utf-8")
        == 0
    );
    /* ERROR leaf to root, then AFTER. */
    TRACE_IS(s, "rb gb b h e ge re a ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_errno_result(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/errno", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    PF_ASSERT_ALWAYS(test_body_is(&res, "Internal Server Error"));
    TRACE_IS(s, "rb gb h ge re ga ra");
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/bad", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/pending", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_before_end(int seed, int i) {
    struct setup s = { .groupBefore = group_before_end };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    /* Route hooks below the group never run, not even AFTER. */
    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 204);
    PF_ASSERT_ALWAYS(test_body_is(&res, ""));
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "Content-Length"));
    TRACE_IS(s, "rb gb! ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_before_throw(int seed, int i) {
    struct setup s = { .groupBefore = group_before_throw };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    /* ERROR and AFTER start at the failing node. */
    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 401);
    PF_ASSERT_ALWAYS(test_body_is(&res, "no"));
    TRACE_IS(s, "rb gb! ge re ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_error_handled(int seed, int i) {
    struct setup s = { .groupError = group_error_handles };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    /* END in an ERROR hook skips the others and the default rendering. */
    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/throw", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 409);
    PF_ASSERT_ALWAYS(test_body_is(&res, "409 taken: 7"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "text/x-custom") == 0
    );
    TRACE_IS(s, "rb gb b h e ge! a ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_after_throw(int seed, int i) {
    struct setup s = { .routeAfter = route_after_throw };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    /* An AFTER failure runs ERROR from that node, then the rest of AFTER. */
    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 502);
    PF_ASSERT_ALWAYS(test_body_is(&res, "after"));
    TRACE_IS(s, "rb gb b h a! e ge re ga ra");
    pstrhttp_response_free(&res);

    /* After a first failure, a second one is rendered without hooks. */
    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/r/throw", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 502);
    PF_ASSERT_ALWAYS(test_body_is(&res, "after"));
    TRACE_IS(s, "rb gb b h e ge re a! ga ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_unmatched(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/nope", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    PF_ASSERT_ALWAYS(test_body_is(&res, "Not Found"));
    TRACE_IS(s, "rb re ra");
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "DELETE", "/g/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 405);
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Allow"), "GET, HEAD, POST") == 0
    );
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/%2e%2e/%2e%2e/x", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    TRACE_IS(s, "rb re ra");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_head(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(run(srv, &s, "HEAD", "/g/ok", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, ""));
    PF_ASSERT_ALWAYS(strcmp(test_header(&res, "Content-Length"), "2") == 0);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Bodies                                                                   */
/* ------------------------------------------------------------------------ */

static int echo(pstrhttp_ctx_t *ctx) {
    const pstring_t *body = pstrhttp_body(ctx);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(body), pstrlen(body));
}

static pstring_t streamed;

static int collect(pstrhttp_ctx_t *ctx, const char *data, size_t length) {
    (void)ctx;
    if (length == 0)
        return pstrcats(&streamed, "<end>", 0) ? ENOMEM : 0;
    if (memchr(data, '!', length))
        return EPERM;
    return pstrcatb(&streamed, data, length) ? ENOMEM : 0;
}

static int streamed_handler(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(
        ctx, 200, NULL, pstrbuf(&streamed), pstrlen(&streamed)
    );
}

static int init_bodies(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *small, *stream;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    small = pstrhttp_group(root, "/small");
    pstrhttp_body_limit(small, 4);
    pstrhttp_route(small, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_body_limit(pstrhttp_route(root, PSTRHTTP_POST, "/none", echo), 0);

    stream = pstrhttp_route(root, PSTRHTTP_POST, "/stream", streamed_handler);
    pstrhttp_body_stream(stream, collect, 8);
    return 0;
}

static int post(
    pstrhttp_t *srv,
    const char *url,
    const char *body,
    const struct pstrhttp_header *headers,
    size_t count,
    struct pstrhttp_response *res
) {
    struct pstrhttp_request req = {
        .method = "POST",
        .url = url,
        .headers = headers,
        .headerCount = count,
        .body = body,
        .bodyLength = strlen(body),
    };
    return pstrhttp_dispatch(srv, &req, res);
}

static int test_body_limits(int seed, int i) {
    static const struct pstrhttp_header chunked[] = {
        { "Transfer-Encoding", "chunked" },
    };
    static const struct pstrhttp_header both[] = {
        { "Transfer-Encoding", "chunked" },
        { "Content-Length", "5" },
    };
    static const struct pstrhttp_header badLength[] = {
        { "Content-Length", "+5" },
    };
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init_bodies, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/echo", "hello", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "hello"));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/small/echo", "1234", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    pstrhttp_response_free(&res);

    /* Rejected from Content-Length, and while reading a chunked body. */
    PF_ASSERT_ALWAYS_EQ(post(srv, "/small/echo", "12345", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 413);
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(post(srv, "/small/echo", "12345", chunked, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 413);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/none", "x", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 413);
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(post(srv, "/none", "", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/echo", "hello", both, 2, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(post(srv, "/echo", "hello", badLength, 1, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_body_stream(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init_bodies, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    streamed = (pstring_t) { 0 };
    PF_ASSERT_ALWAYS_EQ(post(srv, "/stream", "abc", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "abc<end>"));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/stream", "123456789", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 413);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post(srv, "/stream", "a!", NULL, 0, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    pstrhttp_response_free(&res);

    pstrfree(&streamed);
    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Suspension                                                               */
/* ------------------------------------------------------------------------ */

static int suspend_and_resume_inline(pstrhttp_ctx_t *ctx) {
    pstrhttp_suspend(ctx);
    pstrhttp_send(ctx, 201, NULL, "inline", 6);
    pstrhttp_resume(ctx, PSTRHTTP_END);
    return PSTRHTTP_PENDING;
}

static int resume_later(void *arg) {
    pstrhttp_ctx_t *ctx = arg;

    pf_thrd_sleep(&(struct timespec) { 0, 2000000 }, NULL);
    pstrhttp_send(ctx, 202, NULL, "thread", 6);
    pstrhttp_resume(ctx, PSTRHTTP_END);
    return 0;
}

static pf_thrd_t worker;

static int suspend_to_thread(pstrhttp_ctx_t *ctx) {
    pstrhttp_suspend(ctx);
    if (pf_thrd_create(&worker, resume_later, ctx) != pf_thrd_success)
        return pstrhttp_throw(ctx, 500, "no thread");
    return PSTRHTTP_PENDING;
}

static int resume_with_error(void *arg) {
    pstrhttp_ctx_t *ctx = arg;
    pstrhttp_resume(ctx, pstrhttp_throw(ctx, 503, "busy"));
    return 0;
}

static int before_suspend_error(pstrhttp_ctx_t *ctx) {
    pstrhttp_suspend(ctx);
    if (pf_thrd_create(&worker, resume_with_error, ctx) != pf_thrd_success)
        return pstrhttp_throw(ctx, 500, "no thread");
    return PSTRHTTP_PENDING;
}

static int init_suspend(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/inline", suspend_and_resume_inline);
    pstrhttp_route(root, PSTRHTTP_GET, "/thread", suspend_to_thread);
    pstrhttp_use(
        pstrhttp_route(root, PSTRHTTP_GET, "/before", handler_ok),
        PSTRHTTP_PHASE_BEFORE,
        before_suspend_error
    );
    return 0;
}

static int test_suspend(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init_suspend, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/inline", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, "inline"));
    pstrhttp_response_free(&res);

    for (int n = 0; n < 20; n++) {
        PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/thread", NULL, &res), 0);
        pf_thrd_join(worker, NULL);
        PF_ASSERT_ALWAYS_EQ(res.status, 202);
        PF_ASSERT_ALWAYS(test_body_is(&res, "thread"));
        pstrhttp_response_free(&res);

        PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/before", NULL, &res), 0);
        pf_thrd_join(worker, NULL);
        PF_ASSERT_ALWAYS_EQ(res.status, 503);
        PF_ASSERT_ALWAYS(test_body_is(&res, "busy"));
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_pool_reuse(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    size_t pooled = 0;
    (void)seed, (void)i;

    for (int n = 0; n < 200; n++) {
        PF_ASSERT_ALWAYS_EQ(run(srv, &s, "GET", "/g/ok", &res), 0);
        PF_ASSERT_ALWAYS_EQ(res.status, 200);
        pstrhttp_response_free(&res);
    }
    for (size_t k = 0; k < PSTRHTTP__POOL_SHARDS; k++)
        pooled += srv->pool[k].s.size;
    PF_ASSERT_ALWAYS_EQ(pooled, 1);

    test_free(srv);
    return PF_TEST_PASS;
}

/* Deferred calls log what they release. */
struct deferred {
    pstrhttp_ctx_t *ctx;
    const char *name;
};

static char defer_log[256];

static void defer_release(void *value) {
    struct deferred *d = value; /* In the arena, still valid */
    size_t used = strlen(defer_log);

    snprintf(
        defer_log + used,
        sizeof(defer_log) - used,
        "%s%s",
        d->name,
        pstrhttp_aborted(d->ctx) ? "! " : " "
    );
}

/* Defers another one. */
static void defer_nested(void *value) {
    struct deferred *d = value;

    defer_release(d);
    d->name = "nested";
    pstrhttp_defer(d->ctx, defer_release, d);
}

static int defer(pstrhttp_ctx_t *ctx, const char *name, pstrhttp_free_fn *fn) {
    struct deferred *d = allocate(pstrhttp_arena(ctx), sizeof(*d));

    if (!d)
        return ENOMEM;
    d->ctx = ctx;
    d->name = name;
    return pstrhttp_defer(ctx, fn, d);
}

static int defer_before(pstrhttp_ctx_t *ctx) {
    return -defer(ctx, "before", defer_release);
}

/* Too early if anything was released yet. */
static int defer_after(pstrhttp_ctx_t *ctx) {
    return defer_log[0] ? -EINVAL : -defer(ctx, "after", defer_release);
}

static int defer_handler(pstrhttp_ctx_t *ctx) {
    if (defer(ctx, "one", defer_release) || defer(ctx, "two", defer_nested))
        return -ENOMEM;
    return pstrhttp_query(ctx, "fail", 0)
        ? pstrhttp_throw(ctx, 409, "failed")
        : pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

static int defer_stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s || defer(ctx, "stream", defer_release))
        return -ENOMEM;
    pstrhttp_stream_write(s, "data", 4);
    pstrhttp_stream_end(s);
    /* The response isn't sent yet. */
    return defer_log[0] ? -EINVAL : PSTRHTTP_END;
}

static int defer_init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, defer_before);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, defer_after);
    pstrhttp_route(root, PSTRHTTP_GET, "/", defer_handler);
    pstrhttp_route(root, PSTRHTTP_GET, "/stream", defer_stream);
    return 0;
}

static void set_flag(void *value) { *(int *)value = 1; }

static int test_defer(int seed, int i) {
    static const struct {
        const char *url;
        int status;
        const char *log;
    } cases[] = {
        { "/", 200, "after two nested one before " },
        { "/?fail=1", 409, "after two nested one before " },
        { "/stream", 200, "after stream before " },
        { "/none", 404, "after before " },
    };
    struct pstrhttp_response res;
    int error = 0, flag = 0;
    pstrhttp_t *srv = test_build(defer_init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    for (size_t k = 0; k < 2 * sizeof(cases) / sizeof(*cases); k++) {
        size_t at = k % (sizeof(cases) / sizeof(*cases));

        defer_log[0] = '\0';
        PF_ASSERT_ALWAYS_EQ(
            test_request(srv, "GET", cases[at].url, NULL, &res), 0
        );
        PF_ASSERT_ALWAYS_EQ(res.status, cases[at].status);
        PF_ASSERT_ALWAYS_STR_EQ(defer_log, cases[at].log);
        pstrhttp_response_free(&res);
    }
    test_free(srv);

    /* A value is released even if it can't be deferred. */
    PF_ASSERT_ALWAYS_EQ(pstrhttp_defer(NULL, set_flag, &flag), EINVAL);
    PF_ASSERT_ALWAYS_EQ(flag, 1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_defer(NULL, NULL, &flag), EINVAL);
    return PF_TEST_PASS;
}

static int interim(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 102, NULL, "text", 4);
}

static int interim_init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", interim);
    return 0;
}

/* Interim statuses can't end an exchange, with any backend. */
static int test_interim_status(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(interim_init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    PF_ASSERT_ALWAYS(test_body_is(&res, ""));
    pstrhttp_response_free(&res);
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_dispatch_args(int seed, int i) {
    struct setup s = { 0 };
    struct pstrhttp_request req = { 0 };
    struct pstrhttp_response res;
    pstrhttp_t *srv = setup(&s);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), EINVAL);
    req.url = "/";
    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(NULL, &req, &res), EINVAL);
    req.bodyLength = 3;
    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), EINVAL);

    test_free(srv);
    return PF_TEST_PASS;
}

const pf_test_t pipeline_tests[] = {
    { test_order, "order" },
    { test_throw, "throw" },
    { test_errno_result, "errno_result" },
    { test_before_end, "before_end" },
    { test_before_throw, "before_throw" },
    { test_error_handled, "error_handled" },
    { test_after_throw, "after_throw" },
    { test_unmatched, "unmatched" },
    { test_head, "head" },
    { test_body_limits, "body_limits" },
    { test_body_stream, "body_stream" },
    { test_suspend, "suspend" },
    { test_pool_reuse, "pool_reuse" },
    { test_defer, "defer" },
    { test_interim_status, "interim_status" },
    { test_dispatch_args, "dispatch_args" },
    { 0 },
};
