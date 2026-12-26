/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Views: choosing a format, rendering in it, and failures. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"

#include <errno.h>
#include <pstring/http/json.h>
#include <pstring/http/view.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

#ifdef PSTRHTTP_TEST_TEMPLATE
    #include <pstring/http/template.h>
    #define HTML 1
#else
    #define HTML 0
#endif

#define JSON_BODY "{\"age\":30}"

static int user_fields(pserde_t *s, void *value) {
    return pserde_int(s, "age", value);
}

/* ---- Handlers ---- */

static int age = 30;

static int show(pstrhttp_ctx_t *ctx) {
    return pstrhttp_view(ctx, 201, "user", user_fields, &age);
}

/* The template is the one of the route. */
static int routed(pstrhttp_ctx_t *ctx) {
    return pstrhttp_view(ctx, 200, NULL, user_fields, &age);
}

static int view_then_fail(pstrhttp_ctx_t *ctx) {
    show(ctx);
    return pstrhttp_throw(ctx, 409, "taken");
}

static int plain(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "plain", 5);
}

static int after_fails(pstrhttp_ctx_t *ctx) {
    return pstrhttp_throw(ctx, 503, "later");
}

/* An AFTER hook above sees the finished body. */
static int count(pstrhttp_ctx_t *ctx) {
    char size[24];

    snprintf(size, sizeof(size), "%zu", pstrlen(pstrhttp_res_body(ctx)));
    return pstrhttp_set_header(ctx, "X-Size", size) ? -ENOMEM : PSTRHTTP_NEXT;
}

/* An ERROR hook that answers by itself: the view must not replace that. */
static int own_error(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 418, NULL, "own", 3);
}

static int init(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_views views = { .query = "format" }, only = { 0 };
    pstrhttp_node_t *g, *route;

#if HTML
    static const struct pstrhttp_template_def defs[] = {
        { "main", "[{{>content}}]" },
        { "user", "age {{age}}" },
        { "errors/error", "{{status}} {{message}}" },
        { 0 },
    };
    struct pstrhttp_templates t = { .defs = defs, .layout = "main" };

    pstrhttp_use_templates(root, &t);
#endif
    (void)user;

    pstrhttp_use_views(root, &views);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, count);
    pstrhttp_route(root, PSTRHTTP_GET, "/user", show);
    route = pstrhttp_route(root, PSTRHTTP_GET, "/routed", routed);
#if HTML
    pstrhttp_template(route, "user");
#else
    (void)route;
#endif
    pstrhttp_route(root, PSTRHTTP_GET, "/fail", view_then_fail);
    pstrhttp_route(root, PSTRHTTP_GET, "/plain", plain);

    g = pstrhttp_group(root, "/after");
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, after_fails);
    pstrhttp_route(g, PSTRHTTP_GET, "/", show);
    g = pstrhttp_group(root, "/own");
    pstrhttp_use(g, PSTRHTTP_PHASE_ERROR, own_error);
    pstrhttp_route(g, PSTRHTTP_GET, "/", view_then_fail);

    /* Nested: other settings, and hooks that run twice. */
    only.jsonOnly = 1;
    only.query = "as";
    g = pstrhttp_group(root, "/api");
    pstrhttp_use_views(g, &only);
    pstrhttp_route(g, PSTRHTTP_GET, "/user", show);
    g = pstrhttp_group(root, "/accept");
    pstrhttp_use_views(g, NULL);
    pstrhttp_route(g, PSTRHTTP_GET, "/user", show);
    return 0;
}

static pstrhttp_t *build(void) {
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);

    PF_ASSERT_ALWAYS_EQ(error, 0);
    return srv;
}

/* Checks a response, whose `Vary` is `Accept` or missing. */
static void expect(
    pstrhttp_t *srv,
    const char *url,
    const char *accept,
    int status,
    const char *body,
    bool vary
) {
    struct pstrhttp_header header = { "Accept", accept };
    struct pstrhttp_request req = { .url = url,
                                    .headers = &header,
                                    .headerCount = accept != NULL };
    struct pstrhttp_response res;
    const char *value;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    value = test_header(&res, "Vary");
    if (res.status != status || !test_body_is(&res, body)
        || (value != NULL) != vary)
        pf_test_log(
            "%s (%s): %d %.*s, Vary: %s",
            url,
            accept ? accept : "",
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body),
            value ? value : ""
        );
    PF_ASSERT_ALWAYS_EQ(res.status, status);
    PF_ASSERT_ALWAYS(test_body_is(&res, body));
    PF_ASSERT_ALWAYS(vary ? value && !strcmp(value, "Accept") : !value);
    if (body[0] == '{')
        PF_ASSERT_ALWAYS_STR_EQ(
            test_header(&res, "Content-Type"), "application/json"
        );
    pstrhttp_response_free(&res);
}

/* ---- Tests ---- */

static int test_json(int seed, int i) {
    pstrhttp_t *srv = build();
    struct pstrhttp_response res;
    (void)seed, (void)i;

    expect(srv, "/user?format=json", "text/html", 201, JSON_BODY, false);
    expect(srv, "/user", "application/json", 201, JSON_BODY, HTML);
    expect(srv, "/routed?format=json", NULL, 200, JSON_BODY, false);
    expect(srv, "/plain", "application/json", 200, "plain", false);
    expect(
        srv,
        "/fail?format=json",
        NULL,
        409,
        "{\"status\":409,\"message\":\"taken\"}",
        false
    );
    expect(
        srv,
        "/after?format=json",
        NULL,
        503,
        "{\"status\":503,\"message\":\"later\"}",
        false
    );
    expect(srv, "/own?format=json", NULL, 418, "own", false);
    expect(
        srv,
        "/nope",
        "application/json",
        404,
        "{\"status\":404,\"message\":\"Not Found\"}",
        HTML
    );

    /* The nearest settings: only JSON, and another parameter. */
    expect(srv, "/api/user", "text/html", 201, JSON_BODY, false);
    expect(srv, "/api/user?format=html", NULL, 201, JSON_BODY, false);
    expect(
        srv,
        "/api/user?as=html",
        NULL,
        400,
        "{\"status\":400,\"message\":\"Only JSON is available\"}",
        false
    );

    PF_ASSERT_ALWAYS_EQ(
        test_request(srv, "GET", "/user?format=json", NULL, &res), 0
    );
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-Size"), "10");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

#if HTML
static int test_html(int seed, int i) {
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    expect(srv, "/user", NULL, 201, "[age 30]", true);
    expect(srv, "/routed", "text/html", 200, "[age 30]", true);
    expect(
        srv, "/user?format=html", "application/json", 201, "[age 30]", false
    );
    expect(srv, "/user?format=fragment", NULL, 201, "age 30", false);
    expect(srv, "/accept/user?format=json", NULL, 201, "[age 30]", true);

    expect(srv, "/fail", NULL, 409, "[409 taken]", true);
    expect(srv, "/fail?format=fragment", NULL, 409, "409 taken", false);
    expect(srv, "/after", NULL, 503, "[503 later]", true);
    expect(srv, "/own", NULL, 418, "own", false);
    expect(srv, "/nope", NULL, 404, "[404 Not Found]", true);

    /* The failure itself is answered by `Accept`. */
    expect(
        srv,
        "/user?format=xml",
        NULL,
        400,
        "[400 Unknown format, use html, fragment or json]",
        true
    );

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_accept(int seed, int i) {
    static const struct {
        const char *accept;
        bool json;
    } cases[] = {
        { "", false },
        { "*/*", false },
        { "application/json", true },
        { "APPLICATION/JSON; charset=utf-8", true },
        { "application/*", true },
        { "application/json, */*", true },
        { "application/json, text/*", true },
        { "application/json, text/html", false },
        { "application/json, text/html;q=0.9", true },
        { "application/json;q=0.9, text/html", false },
        /* Order doesn't matter, how exact a range is does. */
        { "*/*, text/html;q=0.1", true },
        { "text/html;q=0.1, */*", true },
        { "application/json;q=0, */*;q=0.1", false },
        { "text/html, application/xhtml+xml, application/xml;q=0.9, "
          "image/avif, */*;q=0.8",
          false },
        { "image/png", false },
        { "application/json;q=2", false },
        { "application/json;level=1;q=1.000", true },
    };
    pstrhttp_t *srv = build();
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++)
        expect(
            srv,
            "/user",
            cases[k].accept,
            201,
            cases[k].json ? JSON_BODY : "[age 30]",
            true
        );

    test_free(srv);
    return PF_TEST_PASS;
}
#endif

static int init_none(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", show);
    return 0;
}

static int init_empty(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_views views = { .query = "" };
    (void)user;
    pstrhttp_use_views(root, &views);
    return 0;
}

static int test_misuse(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    pstrhttp_t *srv = test_build(init_none, NULL, &log, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    expect(srv, "/", NULL, 500, "Internal Server Error", false);
    PF_ASSERT_ALWAYS(strstr(log.first, "pstrhttp_use_views") != NULL);
    test_free(srv);

    PF_ASSERT_ALWAYS_NULL(test_build(init_empty, NULL, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_view(NULL, 200, NULL, NULL, NULL), -EINVAL);
    return PF_TEST_PASS;
}

const pf_test_t view_tests[] = {
    { test_json, "json" },
#if HTML
    { test_html, "html" },     { test_accept, "accept" },
#endif
    { test_misuse, "misuse" }, { 0 },
};
