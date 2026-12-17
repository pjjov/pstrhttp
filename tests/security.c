/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Security middleware: secure_equal, bearer tokens, security headers. */

#include "tests.h"

#include "internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static pstrhttp_t *build(pstrhttp_init_fn *init, unsigned flags) {
    struct pstrhttp_opt opt = { .init = init, .flags = flags };
    pstrhttp_t *srv = NULL;

    PF_ASSERT_ALWAYS_EQ(pstrhttp__build(&opt, &srv), 0);
    return srv;
}

/* Dispatches a request with headers; the caller frees `res`. */
static void send(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const struct pstrhttp_header *headers,
    size_t count,
    struct pstrhttp_response *res
) {
    struct pstrhttp_request req = {
        .method = method,
        .url = url,
        .headers = headers,
        .headerCount = count,
    };

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, res), 0);
}

/* Returns true if the response header `name` is `value` (NULL: absent). */
static bool header_is(
    const struct pstrhttp_response *res, const char *name, const char *value
) {
    const char *got = test_header(res, name);

    if (!got || !value) {
        if (got != value)
            fprintf(
                stderr,
                "# %s: \"%s\", expected \"%s\"\n",
                name,
                got ? got : "(none)",
                value ? value : "(none)"
            );
        return got == value;
    }
    if (strcmp(got, value) != 0) {
        fprintf(stderr, "# %s: \"%s\", expected \"%s\"\n", name, got, value);
        return false;
    }
    return true;
}

static int h_text(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

/* ------------------------------------------------------------------------ */
/* secure_equal                                                             */
/* ------------------------------------------------------------------------ */

static int test_secure_equal(int seed, int i) {
    pstring_t a, b, c, d, e, empty;
    (void)seed, (void)i;

    pstrwrap(&a, "token-123", 0, 0);
    pstrwrap(&b, "token-123", 0, 0);
    pstrwrap(&c, "token-124", 0, 0);
    pstrwrap(&d, "token-12", 0, 0);
    pstrwrap(&e, "token-1234", 0, 0);
    pstrwrap(&empty, "", 0, 0);

    PF_ASSERT_ALWAYS(pstrhttp_secure_equal(&a, &b));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&a, &c));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&a, &d));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&d, &a));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&a, &e));
    PF_ASSERT_ALWAYS(pstrhttp_secure_equal(&empty, &empty));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&empty, &a));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(&a, NULL));
    PF_ASSERT_ALWAYS(!pstrhttp_secure_equal(NULL, NULL));
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Bearer tokens                                                            */
/* ------------------------------------------------------------------------ */

static int h_bearer(pstrhttp_ctx_t *ctx) {
    const pstring_t *token = pstrhttp_bearer(ctx);

    if (token && token != pstrhttp_bearer(ctx))
        return -EINVAL;
    if (!token)
        return pstrhttp_send(ctx, 200, NULL, "-", 1);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(token), pstrlen(token));
}

static int init_bearer(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", h_bearer);
    return 0;
}

static bool bearer_is(pstrhttp_t *srv, const char *value, const char *want) {
    struct pstrhttp_header h = { "Authorization", value };
    struct pstrhttp_response res;
    bool ok;

    send(srv, "GET", "/", &h, value ? 1 : 0, &res);
    ok = res.status == 200 && test_body_is(&res, want);
    if (!ok)
        fprintf(
            stderr,
            "# Authorization \"%s\": %d \"%.*s\", expected \"%s\"\n",
            value ? value : "(none)",
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body),
            want
        );
    pstrhttp_response_free(&res);
    return ok;
}

static int test_bearer(int seed, int i) {
    pstrhttp_t *srv = build(init_bearer, 0);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(
        bearer_is(srv, "Bearer abc.DEF-1_2~3+4/5", "abc.DEF-1_2~3+4/5")
    );
    PF_ASSERT_ALWAYS(bearer_is(srv, "bearer   tok==", "tok=="));
    PF_ASSERT_ALWAYS(bearer_is(srv, "  BEARER\ttok  ", "tok"));
    PF_ASSERT_ALWAYS(bearer_is(srv, NULL, "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Basic dXNlcjpwYXNz", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer ", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearertok", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer a b", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer a=b", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer ===", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearer a,b", "-"));
    PF_ASSERT_ALWAYS(bearer_is(srv, "Bearers tok", "-"));

    /* Two Authorization headers are ambiguous. */
    {
        static const struct pstrhttp_header two[] = {
            { "Authorization", "Bearer one" },
            { "authorization", "Bearer two" },
        };
        struct pstrhttp_response res;

        send(srv, "GET", "/", two, 2, &res);
        PF_ASSERT_ALWAYS(test_body_is(&res, "-"));
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Security headers                                                         */
/* ------------------------------------------------------------------------ */

static int h_override(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "X-Frame-Options", "DENY");
    return pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

static int init_headers(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_use_security_headers(root, NULL);
    pstrhttp_route(root, PSTRHTTP_GET, "/plain", h_text);
    pstrhttp_route(root, PSTRHTTP_GET, "/override", h_override);

    g = pstrhttp_group(root, "/csp");
    pstrhttp_use_security_headers(g, "default-src 'self'");
    pstrhttp_route(g, PSTRHTTP_GET, "/x", h_text);
    return 0;
}

static int test_security_headers(int seed, int i) {
    pstrhttp_t *srv = build(init_headers, 0);
    struct pstrhttp_response res;
    (void)seed, (void)i;

    send(srv, "GET", "/plain", NULL, 0, &res);
    PF_ASSERT_ALWAYS(header_is(&res, "X-Content-Type-Options", "nosniff"));
    PF_ASSERT_ALWAYS(
        header_is(&res, "Referrer-Policy", "strict-origin-when-cross-origin")
    );
    PF_ASSERT_ALWAYS(header_is(&res, "X-Frame-Options", "SAMEORIGIN"));
    PF_ASSERT_ALWAYS(header_is(&res, "Strict-Transport-Security", NULL));
    PF_ASSERT_ALWAYS(header_is(&res, "Content-Security-Policy", NULL));
    pstrhttp_response_free(&res);

    /* Handlers can override; unmatched requests get them too. */
    send(srv, "GET", "/override", NULL, 0, &res);
    PF_ASSERT_ALWAYS(header_is(&res, "X-Frame-Options", "DENY"));
    pstrhttp_response_free(&res);

    send(srv, "GET", "/missing", NULL, 0, &res);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    PF_ASSERT_ALWAYS(header_is(&res, "X-Content-Type-Options", "nosniff"));
    pstrhttp_response_free(&res);

    /* Nested: both hooks run, the group's CSP is added once. */
    send(srv, "GET", "/csp/x", NULL, 0, &res);
    PF_ASSERT_ALWAYS(
        header_is(&res, "Content-Security-Policy", "default-src 'self'")
    );
    PF_ASSERT_ALWAYS(header_is(&res, "X-Frame-Options", "SAMEORIGIN"));
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int init_bad_csp(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_use_security_headers(root, "a\r\nb");
    return 0;
}

static int test_security_headers_invalid(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    pstrhttp_t *srv = test_build(init_bad_csp, NULL, &log, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(
        strstr(log.first, "pstrhttp_use_security_headers") != NULL
    );
    return PF_TEST_PASS;
}

/* clang-format off */
const pf_test_t security_tests[] = {
    { test_secure_equal, "secure_equal" },
    { test_bearer, "bearer" },
    { test_security_headers, "security_headers" },
    { test_security_headers_invalid, "security_headers_invalid" },
    { 0 },
};
/* clang-format on */
