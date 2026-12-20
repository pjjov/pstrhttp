/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Request accessors, query and cookie parsing, values and request IDs.
    Handlers write what they see into the response body. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <errno.h>
#include <pstring/format.h>
#include <stdarg.h>
#include <string.h>

static int out(pstrhttp_ctx_t *ctx, const char *fmt, ...) {
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = pstrfmtv(pstrhttp_res_body(ctx), fmt, ap);
    va_end(ap);
    return rc ? -ENOMEM : PSTRHTTP_NEXT;
}

/* Writes a value or "-" for NULL. */
static int show(pstrhttp_ctx_t *ctx, const pstring_t *value) {
    return value ? out(ctx, "[%P]", value) : out(ctx, "-");
}

static int h_params(pstrhttp_ctx_t *ctx) {
    int64_t n = 0;
    int rc;

    show(ctx, pstrhttp_param(ctx, "id"));
    show(ctx, pstrhttp_param(ctx, "rest"));
    show(ctx, pstrhttp_param(ctx, "nope"));
    rc = pstrhttp_param_int(ctx, "id", &n);
    out(ctx, " %d %lld", rc, (long long)n);
    rc = pstrhttp_param_int(ctx, "nope", &n);
    return out(ctx, " %d", rc);
}

static int h_query(pstrhttp_ctx_t *ctx) {
    show(ctx, pstrhttp_query(ctx, "a", 0));
    show(ctx, pstrhttp_query(ctx, "a", 1));
    show(ctx, pstrhttp_query(ctx, "a", 2));
    show(ctx, pstrhttp_query(ctx, "b c", 0));
    show(ctx, pstrhttp_query(ctx, "flag", 0));
    show(ctx, pstrhttp_query(ctx, "bad", 0));
    return show(ctx, pstrhttp_query(ctx, "z", 0));
}

static int count_headers(const pstring_t *n, const pstring_t *v, void *user) {
    (void)n, (void)v;
    return ++*(int *)user == 2 ? 99 : 0;
}

static int h_headers(pstrhttp_ctx_t *ctx) {
    int count = 0, rc;

    show(ctx, pstrhttp_header(ctx, "x-multi", 0));
    show(ctx, pstrhttp_header(ctx, "X-MULTI", 1));
    show(ctx, pstrhttp_header(ctx, "x-multi", 2));
    rc = pstrhttp_header_each(ctx, count_headers, &count);
    return out(ctx, " %d %d", rc, count);
}

static int h_cookies(pstrhttp_ctx_t *ctx) {
    show(ctx, pstrhttp_cookie(ctx, "a"));
    show(ctx, pstrhttp_cookie(ctx, "b"));
    show(ctx, pstrhttp_cookie(ctx, "q"));
    show(ctx, pstrhttp_cookie(ctx, "empty"));
    show(ctx, pstrhttp_cookie(ctx, "bad name"));
    return show(ctx, pstrhttp_cookie(ctx, "late"));
}

static int h_info(pstrhttp_ctx_t *ctx) {
    show(ctx, pstrhttp_method_name(ctx));
    out(ctx, "%u", pstrhttp_method(ctx));
    show(ctx, pstrhttp_url(ctx));
    show(ctx, pstrhttp_path(ctx));
    show(ctx, pstrhttp_remote_addr(ctx));
    out(ctx, "%d%d", pstrhttp_is_secure(ctx), pstrhttp_aborted(ctx));
    out(ctx, "%s", pstrhttp_route_name(ctx));
    return out(ctx, "%d", pstrhttp_route_of(ctx) != NULL);
}

PSTRHTTP_KEY(static, ROOT_KEY, "root");
PSTRHTTP_KEY(static, GROUP_KEY, "group");
PSTRHTTP_KEY(static, CTX_KEY, "ctx");

static int set_ctx_value(pstrhttp_ctx_t *ctx) {
    return pstrhttp_ctx_set(ctx, &CTX_KEY, "ctx")
            || pstrhttp_ctx_set(ctx, &GROUP_KEY, "override")
        ? -ENOMEM
        : PSTRHTTP_NEXT;
}

static int h_values(pstrhttp_ctx_t *ctx) {
    const char *r = pstrhttp_get(ctx, &ROOT_KEY);
    const char *g = pstrhttp_get(ctx, &GROUP_KEY);
    const char *c = pstrhttp_get(ctx, &CTX_KEY);

    return out(ctx, "%s %s %s", r ? r : "-", g ? g : "-", c ? c : "-");
}

static int h_request_id(pstrhttp_ctx_t *ctx) {
    const pstring_t *id = pstrhttp_request_id(ctx);
    PF_ASSERT_ALWAYS(id == pstrhttp_request_id(ctx));
    return show(ctx, id);
}

static int init(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_set(root, &ROOT_KEY, "root", NULL);
    pstrhttp_route(root, PSTRHTTP_GET, "/p/:id/*rest", h_params);
    pstrhttp_route(root, PSTRHTTP_GET, "/q", h_query);
    pstrhttp_route(root, PSTRHTTP_GET, "/h", h_headers);
    pstrhttp_route(root, PSTRHTTP_GET, "/c", h_cookies);
    pstrhttp_name(pstrhttp_route(root, PSTRHTTP_ANY, "/info", h_info), "info");
    pstrhttp_route(root, PSTRHTTP_GET, "/id", h_request_id);

    g = pstrhttp_group(root, "/v");
    pstrhttp_set(g, &GROUP_KEY, "group", NULL);
    pstrhttp_route(g, PSTRHTTP_GET, "/plain", h_values);
    pstrhttp_use(
        pstrhttp_route(g, PSTRHTTP_GET, "/ctx", h_values),
        PSTRHTTP_PHASE_BEFORE,
        set_ctx_value
    );
    return 0;
}

/* Dispatches and checks the body. */
static int expect(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const struct pstrhttp_header *headers,
    size_t count,
    const char *body
) {
    struct pstrhttp_request req = {
        .method = method,
        .url = url,
        .headers = headers,
        .headerCount = count,
    };
    struct pstrhttp_response res;
    int ok;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    ok = res.status == 200 && test_body_is(&res, body);
    if (!ok)
        pf_test_log(
            "%s %s: %d \"%.*s\", expected \"%s\"",
            method,
            url,
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body),
            body
        );
    pstrhttp_response_free(&res);
    return ok;
}

static pstrhttp_t *build(void) {
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_EQ(error, 0);
    return srv;
}

static int test_params(int seed, int i) {
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(
        expect(srv, "GET", "/p/42/a/b", NULL, 0, "[42][a/b]- 0 42 2")
    );
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/p/-7/", NULL, 0, "[-7][]- 0 -7 2"));
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/p/x1/r", NULL, 0, "[x1][r]- 22 0 2"));
    PF_ASSERT_ALWAYS(expect(
        srv,
        "GET",
        "/p/99999999999999999999/r",
        NULL,
        0,
        "[99999999999999999999][r]- 34 0 2"
    ));
    /* Parameters are decoded with the path. */
    PF_ASSERT_ALWAYS(expect(
        srv, "GET", "/p/a%20b/%C3%A9", NULL, 0, "[a b][\xC3\xA9]- 22 0 2"
    ));

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_query(int seed, int i) {
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(expect(
        srv,
        "GET",
        "/q?a=1&a=%32&&b+c=x+y&flag&bad=%zz&a=3#frag&z=1",
        NULL,
        0,
        "[1][2][3][x y][]--"
    ));
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/q", NULL, 0, "-------"));
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/q?", NULL, 0, "-------"));
    /* Encoded NUL is dropped, '=' in values is kept. */
    PF_ASSERT_ALWAYS(
        expect(srv, "GET", "/q?a=%00&a=x=y&a=%", NULL, 0, "[x=y]------")
    );

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_headers(int seed, int i) {
    static const struct pstrhttp_header h[] = {
        { "X-Multi", "one" },
        { "Other", "x" },
        { "x-multi", "two" },
    };
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(expect(srv, "GET", "/h", h, 3, "[one][two]- 99 2"));
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/h", NULL, 0, "--- 0 0"));

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_cookies(int seed, int i) {
    static const struct pstrhttp_header h[] = {
        { "Cookie", "a=1; b = two ;q=\"quoted\"; empty=; junk; bad name=x" },
        { "Cookie", "late=yes;a=ignored" },
    };
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(
        expect(srv, "GET", "/c", h, 2, "[1][two][quoted][]-[yes]")
    );
    PF_ASSERT_ALWAYS(expect(srv, "GET", "/c", NULL, 0, "------"));

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_info(int seed, int i) {
    struct pstrhttp_request req = {
        .method = "PATCH",
        .url = "/./info/?x=1",
        .remoteAddr = "10.0.0.1",
    };
    struct pstrhttp_response res;
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    PF_ASSERT_ALWAYS(
        test_body_is(&res, "[PATCH]32[/./info/?x=1][/info][10.0.0.1]00info1")
    );
    pstrhttp_response_free(&res);

    /* Unknown methods are OTHER; default address. */
    PF_ASSERT_ALWAYS(expect(
        srv,
        "BREW",
        "/info",
        NULL,
        0,
        "[BREW]32768[/info][/info][127.0.0.1]00info1"
    ));

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_values(int seed, int i) {
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(expect(srv, "GET", "/v/plain", NULL, 0, "root group -"));
    PF_ASSERT_ALWAYS(
        expect(srv, "GET", "/v/ctx", NULL, 0, "root override ctx")
    );

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_request_id(int seed, int i) {
    static const struct pstrhttp_header good[] = {
        { "X-Request-Id", "abc-123.x_y:z" },
    };
    static const struct pstrhttp_header bad[] = {
        { "X-Request-Id", "has space" },
    };
    struct pstrhttp_response a, b;
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(expect(srv, "GET", "/id", good, 1, "[abc-123.x_y:z]"));

    struct pstrhttp_request req = { .url = "/id",
                                    .headers = bad,
                                    .headerCount = 1 };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &a), 0);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, NULL, "/id", NULL, &b), 0);

    /* Generated: 16 hex digits in brackets, different each time. */
    PF_ASSERT_ALWAYS_EQ(pstrlen(&a.body), 18);
    PF_ASSERT_ALWAYS_EQ(pstrlen(&b.body), 18);
    PF_ASSERT_ALWAYS(pstrequal(&a.body, &b.body) != PSTRING_TRUE);

    pstrhttp_response_free(&a);
    pstrhttp_response_free(&b);
    test_free(srv);
    return PF_TEST_PASS;
}

const pf_test_t request_tests[] = {
    { test_params, "params" },
    { test_query, "query" },
    { test_headers, "headers" },
    { test_cookies, "cookies" },
    { test_info, "info" },
    { test_values, "values" },
    { test_request_id, "request_id" },
    { 0 },
};
