/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Response status, headers, body, redirects and cookies. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/response.h"

#include <errno.h>
#include <pstring/transform.h>
#include <string.h>

static int h_headers(pstrhttp_ctx_t *ctx) {
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-A", "1"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_add_header(ctx, "x-a", "2"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_add_header(ctx, "X-B", "keep\tme"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-C", "gone"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_remove_header(ctx, "x-c"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-D", "old"), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "x-d", "new"), 0);

    /* Injection and framing headers are refused. */
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-E", "a\r\nX-F: b"), EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-E", "a\nb"), EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X E", "a"), EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X:E", "a"), EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "", "a"), EINVAL);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_set_header(ctx, "Content-Length", "1"), EINVAL
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_add_header(ctx, "transfer-encoding", "chunked"), EINVAL
    );
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_header(ctx, "X-E", NULL), EINVAL);

    pstrhttp_status(ctx, 99);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_get_status(ctx), 200);
    pstrhttp_status(ctx, 418);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_get_status(ctx), 418);

    pstrcats(pstrhttp_res_body(ctx), "appended", 0);
    return PSTRHTTP_NEXT;
}

static int h_send(pstrhttp_ctx_t *ctx) {
    pstrcats(pstrhttp_res_body(ctx), "replaced", 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_send(ctx, 1000, NULL, "x", 1), -EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_send(ctx, 200, NULL, NULL, 1), -EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_send(ctx, 200, "bad\ntype", "x", 1), -EINVAL);
    return pstrhttp_send(ctx, 201, "application/json", "{}", 2);
}

static int h_redirect(pstrhttp_ctx_t *ctx) {
    PF_ASSERT_ALWAYS_EQ(pstrhttp_redirect(ctx, 200, "/x"), -EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_redirect(ctx, 302, "/x\r\n"), -EINVAL);
    return pstrhttp_redirect(ctx, 303, "/elsewhere");
}

static int h_cookies(pstrhttp_ctx_t *ctx) {
    struct pstrhttp_cookie c = { .name = "sid", .value = "abc" };

    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), 0);

    c = (struct pstrhttp_cookie) {
        .name = "full",
        .value = "v",
        .path = "/app",
        .domain = "example.com",
        .maxAge = 3600,
        .flags = PSTRHTTP_COOKIE_SECURE | PSTRHTTP_COOKIE_HTTPONLY
            | PSTRHTTP_COOKIE_STRICT,
    };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), 0);

    c = (struct pstrhttp_cookie) { .name = "old", .maxAge = -1 };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), 0);

    /* Rejected: bad name, bad value, injected attributes, SameSite rules. */
    c = (struct pstrhttp_cookie) { .name = "a b", .value = "v" };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);
    c = (struct pstrhttp_cookie) { .name = "a", .value = "v;x=y" };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);
    c = (struct pstrhttp_cookie) { .name = "a", .value = "v", .path = "/;x" };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);
    c = (struct pstrhttp_cookie) { .name = "a",
                                   .value = "v",
                                   .domain = "x\r\n" };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);
    c = (struct pstrhttp_cookie) { .name = "a",
                                   .value = "v",
                                   .flags = PSTRHTTP_COOKIE_NONE };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);
    c.flags = PSTRHTTP_COOKIE_LAX | PSTRHTTP_COOKIE_STRICT;
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), EINVAL);

    c = (struct pstrhttp_cookie) {
        .name = "x",
        .value = "",
        .flags = PSTRHTTP_COOKIE_NONE | PSTRHTTP_COOKIE_SECURE,
    };
    PF_ASSERT_ALWAYS_EQ(pstrhttp_set_cookie(ctx, &c), 0);
    return PSTRHTTP_NEXT;
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/headers", h_headers);
    pstrhttp_route(root, PSTRHTTP_GET, "/send", h_send);
    pstrhttp_route(root, PSTRHTTP_GET, "/redirect", h_redirect);
    pstrhttp_route(root, PSTRHTTP_GET, "/cookies", h_cookies);
    return 0;
}

static pstrhttp_t *build(void) {
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_EQ(error, 0);
    return srv;
}

static int headers_are(const struct pstrhttp_response *res, const char *raw) {
    size_t length = strlen(raw);
    return pstrlen(&res->headers) == length
        && memcmp(pstrbuf(&res->headers), raw, length) == 0;
}

static int test_headers(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/headers", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 418);
    PF_ASSERT_ALWAYS(test_body_is(&res, "appended"));
    PF_ASSERT_ALWAYS(headers_are(
        &res,
        "X-A: 1\r\n"
        "x-a: 2\r\n"
        "X-B: keep\tme\r\n"
        "x-d: new\r\n"
        "Content-Length: 8\r\n"
    ));
    PF_ASSERT_ALWAYS(strcmp(test_header(&res, "x-A"), "1") == 0);
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "X-C"));
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "X"));
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_send(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/send", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, "{}"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "application/json") == 0
    );
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/redirect", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 303);
    PF_ASSERT_ALWAYS(strcmp(test_header(&res, "Location"), "/elsewhere") == 0);
    PF_ASSERT_ALWAYS(test_body_is(&res, ""));
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_cookies(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/cookies", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(headers_are(
        &res,
        "Set-Cookie: sid=abc; Path=/\r\n"
        "Set-Cookie: full=v; Path=/app; Domain=example.com; Max-Age=3600; "
        "Secure; HttpOnly; SameSite=Strict\r\n"
        "Set-Cookie: old=; Path=/; Max-Age=0; "
        "Expires=Thu, 01 Jan 1970 00:00:00 GMT\r\n"
        "Set-Cookie: x=; Path=/; Secure; SameSite=None\r\n"
        "Content-Length: 0\r\n"
    ));
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_reason(int seed, int i) {
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS(strcmp(pstrhttp__reason(404), "Not Found") == 0);
    PF_ASSERT_ALWAYS(strcmp(pstrhttp__reason(299), "Unknown") == 0);
    return PF_TEST_PASS;
}

const pf_test_t response_tests[] = {
    { test_headers, "headers" },
    { test_send, "send" },
    { test_cookies, "cookies" },
    { test_reason, "reason" },
    { 0 },
};
