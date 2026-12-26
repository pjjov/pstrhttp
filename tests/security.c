/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Security middleware: secure_equal, bearer tokens, security headers,
    trusted proxies, rate limits, CORS. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "middleware/middleware.h"

#include <cpolyfill/threads.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <pstring/format.h>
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
            pf_test_log(
                "%s: \"%s\", expected \"%s\"",
                name,
                got ? got : "(none)",
                value ? value : "(none)"
            );
        return got == value;
    }
    if (strcmp(got, value) != 0) {
        pf_test_log("%s: \"%s\", expected \"%s\"", name, got, value);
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
        pf_test_log(
            "Authorization \"%s\": %d \"%.*s\", expected \"%s\"",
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

/* ------------------------------------------------------------------------ */
/* Trusted proxies                                                          */
/* ------------------------------------------------------------------------ */

static int h_client(pstrhttp_ctx_t *ctx) {
    const pstring_t *addr = pstrhttp_remote_addr(ctx);
    pstring_t *body = pstrhttp_res_body(ctx);

    return pstrfmt(body, "%P %d", addr, pstrhttp_is_secure(ctx)) ? -ENOMEM
                                                                 : PSTRHTTP_END;
}

static int init_client(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_use_security_headers(root, NULL);
    pstrhttp_route(root, PSTRHTTP_GET, "/", h_client);
    return 0;
}

/* Sends up to two headers; checks "address secure". */
static bool client_is(
    pstrhttp_t *srv,
    const char *n1,
    const char *v1,
    const char *n2,
    const char *v2,
    const char *want
) {
    struct pstrhttp_header h[2] = { { n1, v1 }, { n2, v2 } };
    struct pstrhttp_response res;
    bool ok;

    send(srv, "GET", "/", h, n2 ? 2 : n1 ? 1 : 0, &res);
    ok = res.status == 200 && test_body_is(&res, want);
    if (!ok)
        pf_test_log(
            "%s: %s / %s: %s -> %d \"%.*s\", expected \"%s\"",
            n1 ? n1 : "-",
            v1 ? v1 : "-",
            n2 ? n2 : "-",
            v2 ? v2 : "-",
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body),
            want
        );
    pstrhttp_response_free(&res);
    return ok;
}

static int test_proxy_untrusted(int seed, int i) {
    pstrhttp_t *srv = build(init_client, 0);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(client_is(
        srv,
        "X-Forwarded-For",
        "1.2.3.4",
        "Forwarded",
        "for=5.6.7.8;proto=https",
        "127.0.0.1 0"
    ));
    test_free(srv);
    return PF_TEST_PASS;
}

static int test_proxy_x_forwarded(int seed, int i) {
    static const char *const xff = "X-Forwarded-For",
                             *const xfp = "X-Forwarded-Proto";
    pstrhttp_t *srv = build(init_client, PSTRHTTP_OPT_TRUST_PROXY);
    struct pstrhttp_response res;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(client_is(srv, NULL, NULL, NULL, NULL, "127.0.0.1 0"));
    /* The last entry is the one the proxy added. */
    PF_ASSERT_ALWAYS(
        client_is(srv, xff, "6.6.6.6, 10.0.0.2", NULL, NULL, "10.0.0.2 0")
    );
    PF_ASSERT_ALWAYS(client_is(
        srv, xff, "6.6.6.6", xff, "7.7.7.7, 10.0.0.3:8080", "10.0.0.3 0"
    ));
    PF_ASSERT_ALWAYS(
        client_is(srv, xff, " 2001:db8::1 ", NULL, NULL, "2001:db8::1 0")
    );
    PF_ASSERT_ALWAYS(
        client_is(srv, xff, "[2001:db8::2]:443", NULL, NULL, "2001:db8::2 0")
    );
    PF_ASSERT_ALWAYS(
        client_is(srv, xff, "10.0.0.4", xfp, "https", "10.0.0.4 1")
    );
    PF_ASSERT_ALWAYS(
        client_is(srv, xfp, "http, HTTPS", NULL, NULL, "127.0.0.1 1")
    );
    PF_ASSERT_ALWAYS(client_is(srv, xfp, "ftp", NULL, NULL, "127.0.0.1 0"));

    /* Not addresses: the connection's address stays. */
    static const char *const bad[] = {
        "unknown",
        "256.1.1.1",
        "1.2.3",
        "1.2.3.4.5",
        "1.2.3.4:",
        "1.2.3.4:x",
        "1.2.3.4:123456",
        "[::1",
        "[::1]x",
        "::g",
        "a b",
        "",
        "1.2.3.4 ,",
        "2001:db8::1%eth0",
        "[1.2.3.4]",
    };
    for (size_t k = 0; k < sizeof(bad) / sizeof(*bad); k++)
        PF_ASSERT_ALWAYS(
            client_is(srv, xff, bad[k], NULL, NULL, "127.0.0.1 0")
        );

    /* HSTS follows the forwarded scheme. */
    {
        struct pstrhttp_header h = { xfp, "https" };
        send(srv, "GET", "/", &h, 1, &res);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Strict-Transport-Security", "max-age=31536000")
        );
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_proxy_forwarded(int seed, int i) {
    static const char *const fwd = "Forwarded";
    pstrhttp_t *srv = build(init_client, PSTRHTTP_OPT_TRUST_PROXY);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(client_is(
        srv,
        fwd,
        "for=192.0.2.60;proto=http;by=203.0.113.43, "
        "For=\"[2001:db8:cafe::17]:4711\";Proto=HTTPS",
        NULL,
        NULL,
        "2001:db8:cafe::17 1"
    ));
    PF_ASSERT_ALWAYS(client_is(
        srv, fwd, "for=1.1.1.1", fwd, "for=2.2.2.2 ; proto=http", "2.2.2.2 0"
    ));
    /* Commas and semicolons in quoted strings don't split. */
    PF_ASSERT_ALWAYS(client_is(
        srv, fwd, "for=\"x,y;z\", for=\"3.3.3.3:80\"", NULL, NULL, "3.3.3.3 0"
    ));
    PF_ASSERT_ALWAYS(client_is(
        srv, fwd, "for=4.4.4.4;by=\"a;b\";proto=https", NULL, NULL, "4.4.4.4 1"
    ));
    /* Forwarded wins over X-Forwarded-For, even without `for`. */
    PF_ASSERT_ALWAYS(client_is(
        srv, fwd, "by=10.0.0.1", "X-Forwarded-For", "5.5.5.5", "127.0.0.1 0"
    ));
    /* Obfuscated, unknown and malformed values are ignored. */
    static const char *const bad[] = {
        "for=_hidden", "for=unknown", "for=\"1.2.3.4",  "for=\"1.2.\\3.4\"",
        "for",         "=1.2.3.4",    "for=\"[::1]\"x", "for=1.2.3.4, ",
    };
    for (size_t k = 0; k < sizeof(bad) / sizeof(*bad); k++)
        PF_ASSERT_ALWAYS(
            client_is(srv, fwd, bad[k], NULL, NULL, "127.0.0.1 0")
        );

    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Rate limits                                                              */
/* ------------------------------------------------------------------------ */

static pstrhttp_node_t *slowGroup;

static int init_limits(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g;
    (void)user;

    g = pstrhttp_group(root, "/a");
    pstrhttp_use_rate_limit(g, 3, 60000);
    pstrhttp_route(g, PSTRHTTP_GET, "", h_text);

    /* Nested: both limits apply. */
    g = pstrhttp_group(g, "/login");
    pstrhttp_use_rate_limit(g, 1, 60000);
    pstrhttp_route(g, PSTRHTTP_GET, "", h_text);

    g = pstrhttp_group(root, "/slow");
    slowGroup = g;
    pstrhttp_use_rate_limit(g, 1, 60000);
    pstrhttp_route(g, PSTRHTTP_GET, "", h_text);

    g = pstrhttp_group(root, "/fast");
    pstrhttp_use_rate_limit(g, 2, 100);
    pstrhttp_route(g, PSTRHTTP_GET, "", h_text);
    return 0;
}

/* Sends a request from `addr`; returns the status, writes Retry-After. */
static int from(
    pstrhttp_t *srv, const char *url, const char *addr, char *retry
) {
    struct pstrhttp_request req = { .url = url, .remoteAddr = addr };
    struct pstrhttp_response res;
    const char *value;
    size_t length = 0;
    int status;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    status = res.status;
    /* Not `test_header`: its buffer is shared by the threads. */
    value = pstrhttp_response_header(&res, "Retry-After", &length);
    if (retry)
        snprintf(
            retry, 24, "%.*s", value ? (int)length : 1, value ? value : "-"
        );
    pstrhttp_response_free(&res);
    return status;
}

static int test_rate_limit(int seed, int i) {
    pstrhttp_t *srv = build(init_limits, 0);
    char retry[24];
    (void)seed, (void)i;

    /* A burst of 3, then one every 20 s. */
    for (int k = 0; k < 3; k++)
        PF_ASSERT_ALWAYS_EQ(from(srv, "/a", "10.0.0.1", retry), 200);
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a", "10.0.0.1", retry), 429);
    PF_ASSERT_ALWAYS_STR_EQ(retry, "20");
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a", "10.0.0.1", retry), 429);

    /* Other addresses have their own allowance. */
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a", "10.0.0.2", retry), 200);
    PF_ASSERT_ALWAYS_STR_EQ(retry, "-");

    /* The stricter group limit, after the root one let it through. */
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a/login", "10.0.0.3", NULL), 200);
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a/login", "10.0.0.3", retry), 429);
    PF_ASSERT_ALWAYS_STR_EQ(retry, "60");
    PF_ASSERT_ALWAYS_EQ(from(srv, "/a", "10.0.0.3", NULL), 200);

    test_free(srv);
    return PF_TEST_PASS;
}

/* An IPv6 /64 is one client, and a mapped IPv4 address the plain one. */
static int test_rate_limit_clients(int seed, int i) {
    static const struct {
        const char *addr;
        int status;
    } steps[] = {
        { "2001:db8:1:2::1", 200 },
        { "2001:db8:1:2:ffff:ffff:ffff:ffff", 429 },
        { "2001:DB8:1:2:0::7", 429 },
        { "2001:db8:1:3::1", 200 },
        { "fe80::1%eth0", 200 },
        { "fe80::2%eth0", 429 },
        { "::ffff:10.0.0.1", 200 },
        { "10.0.0.1", 429 },
        { "::ffff:10.0.0.2", 200 },
        /* Not addresses: compared as text. */
        { "", 200 },
        { "", 429 },
        { "unix", 200 },
        { "unix:2", 200 },
        { "unix", 429 },
        { "a name that is much longer than any address could ever be", 200 },
        { "a name that is much longer than any address could ever be", 429 },
    };
    pstrhttp_t *srv = build(init_limits, 0);
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(steps) / sizeof(*steps); k++) {
        int status = from(srv, "/slow", steps[k].addr, NULL);

        if (status != steps[k].status)
            pf_test_log("'%s': %d", steps[k].addr, status);
        PF_ASSERT_ALWAYS_EQ(status, steps[k].status);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_rate_limit_refill(int seed, int i) {
    pstrhttp_t *srv = build(init_limits, 0);
    char retry[24];
    (void)seed, (void)i;

    /* 2 per 100 ms: one more every 50 ms. */
    PF_ASSERT_ALWAYS_EQ(from(srv, "/fast", "10.0.0.1", NULL), 200);
    PF_ASSERT_ALWAYS_EQ(from(srv, "/fast", "10.0.0.1", NULL), 200);
    PF_ASSERT_ALWAYS_EQ(from(srv, "/fast", "10.0.0.1", retry), 429);
    PF_ASSERT_ALWAYS_STR_EQ(retry, "1");

    pf_sleep_ns(120000000u);
    PF_ASSERT_ALWAYS_EQ(from(srv, "/fast", "10.0.0.1", NULL), 200);

    test_free(srv);
    return PF_TEST_PASS;
}

/* Many addresses: shards stay bounded, and pruning drops the entries
   closest to a full allowance, not the ones just limited. */
static int test_rate_limit_bound(int seed, int i) {
    pstrhttp_t *srv = build(init_limits, 0);
    char addr[32];
    size_t count;
    (void)seed, (void)i;

    for (unsigned k = 0; k < 100000; k++) {
        snprintf(
            addr, sizeof(addr), "10.%u.%u.%u", k >> 16, (k >> 8) & 255, k & 255
        );
        PF_ASSERT_ALWAYS_EQ(from(srv, "/slow", addr, NULL), 200);
    }
    count = pstrhttp__rate_limit_count(slowGroup);
    PF_ASSERT_ALWAYS(count <= 16 * 4096);
    PF_ASSERT_ALWAYS(count >= 16 * 4096 / 4);

    /* The last address is among the most constrained: still limited. */
    PF_ASSERT_ALWAYS_EQ(from(srv, "/slow", addr, NULL), 429);

    test_free(srv);
    return PF_TEST_PASS;
}

struct flood {
    pstrhttp_t *srv;
    unsigned id;
    int limited;
};

static int flood_thread(void *arg) {
    struct flood *f = arg;
    char addr[32];

    for (unsigned k = 0; k < 3000; k++) {
        /* 300 addresses shared by the threads, each on both routes. */
        unsigned m = k % 300;

        snprintf(addr, sizeof(addr), "10.9.%u.%u", m >> 8, m & 255);
        if (from(f->srv, (k / 300) & 1 ? "/slow" : "/a", addr, NULL) == 429)
            f->limited++;
    }
    (void)f->id;
    return 0;
}

static int test_rate_limit_threads(int seed, int i) {
    pstrhttp_t *srv = build(init_limits, 0);
    struct flood f[4];
    pf_thrd_t t[4];
    int limited = 0;
    (void)seed, (void)i;

    for (unsigned k = 0; k < 4; k++) {
        f[k] = (struct flood) { srv, k, 0 };
        PF_ASSERT_ALWAYS_EQ(
            pf_thrd_create(&t[k], flood_thread, &f[k]), pf_thrd_success
        );
    }
    for (unsigned k = 0; k < 4; k++) {
        pf_thrd_join(t[k], NULL);
        limited += f[k].limited;
    }

    /* 300 addresses: each gets 1 on /slow and 3 on /a, of 6000 each. */
    PF_ASSERT_ALWAYS_EQ(limited, 12000 - 300 - 900);

    test_free(srv);
    return PF_TEST_PASS;
}

static int init_bad_limit(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_use_rate_limit(root, 0, 1000);
    return 0;
}

static int test_rate_limit_invalid(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    pstrhttp_t *srv = test_build(init_bad_limit, NULL, &log, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(strstr(log.first, "pstrhttp_use_rate_limit") != NULL);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* CORS                                                                     */
/* ------------------------------------------------------------------------ */

static int guard(pstrhttp_ctx_t *ctx) {
    return pstrhttp_bearer(ctx) ? PSTRHTTP_NEXT
                                : pstrhttp_throw(ctx, 401, "No token");
}

static int init_cors(pstrhttp_node_t *root, void *user) {
    static const char *const apiOrigins[] = { "https://a.example",
                                              "https://b.example",
                                              NULL };
    static const char *const anyOrigin[] = { "*", NULL };
    struct pstrhttp_cors api = {
        .origins = apiOrigins,
        .headers = "Content-Type, Authorization",
        .exposeHeaders = "X-Total",
        .maxAge = 600,
        .credentials = 1,
    };
    struct pstrhttp_cors open = {
        .origins = anyOrigin,
        .methods = PSTRHTTP_GET | PSTRHTTP_POST,
    };
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/public", h_text);

    /* The guard comes after CORS: preflights must not need a token. */
    g = pstrhttp_group(root, "/api");
    pstrhttp_use_cors(g, &api);
    pstrhttp_use(g, PSTRHTTP_PHASE_BEFORE, guard);
    pstrhttp_route(g, PSTRHTTP_GET | PSTRHTTP_POST, "/items", h_text);
    pstrhttp_route(g, PSTRHTTP_PUT, "/items/:id", h_text);
    pstrhttp_route(g, PSTRHTTP_GET | PSTRHTTP_OPTIONS, "/opt", h_text);

    g = pstrhttp_group(root, "/open");
    pstrhttp_use_cors(g, &open);
    pstrhttp_route(g, PSTRHTTP_GET, "/x", h_text);
    return 0;
}

#define ORIGIN_A { "Origin", "https://a.example" }
#define ACRM(m) { "Access-Control-Request-Method", m }

static int test_cors_preflight(int seed, int i) {
    pstrhttp_t *srv = build(init_cors, 0);
    struct pstrhttp_response res;
    (void)seed, (void)i;

    {
        struct pstrhttp_header h[] = {
            ORIGIN_A,
            ACRM("POST"),
            { "Access-Control-Request-Headers", "content-type" },
        };
        send(srv, "OPTIONS", "/api/items", h, 3, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS_EQ(pstrlen(&res.body), 0);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Origin", "https://a.example")
        );
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Credentials", "true")
        );
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Methods", "GET, HEAD, POST")
        );
        PF_ASSERT_ALWAYS(header_is(
            &res, "Access-Control-Allow-Headers", "Content-Type, Authorization"
        ));
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Max-Age", "600"));
        PF_ASSERT_ALWAYS(header_is(
            &res,
            "Vary",
            "Origin, Access-Control-Request-Method, "
            "Access-Control-Request-Headers"
        ));
        PF_ASSERT_ALWAYS(header_is(&res, "Allow", NULL));
        pstrhttp_response_free(&res);
    }

    /* Other routes of the path; an origin that isn't allowed. */
    {
        struct pstrhttp_header h[] = { ORIGIN_A, ACRM("PUT") };
        send(srv, "OPTIONS", "/api/items/7", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Methods", "PUT")
        );
        pstrhttp_response_free(&res);

        h[0].value = "https://evil.example";
        send(srv, "OPTIONS", "/api/items/7", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", NULL));
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Methods", NULL));
        pstrhttp_response_free(&res);
    }

    /* A method the path doesn't take still gets the list. */
    {
        struct pstrhttp_header h[] = { ORIGIN_A, ACRM("DELETE") };
        send(srv, "OPTIONS", "/api/items", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Methods", "GET, HEAD, POST")
        );
        pstrhttp_response_free(&res);
    }

    /* Any origin, configured methods, no credentials. */
    {
        struct pstrhttp_header h[] = { { "Origin", "https://z.example" },
                                       ACRM("GET") };
        send(srv, "OPTIONS", "/open/x", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", "*"));
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Methods", "GET, POST")
        );
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Credentials", NULL)
        );
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Max-Age", NULL));
        pstrhttp_response_free(&res);
    }

    /* A route that takes OPTIONS: the hook answers, the guard is
       skipped. */
    {
        struct pstrhttp_header h[] = { ORIGIN_A, ACRM("GET") };
        send(srv, "OPTIONS", "/api/opt", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 204);
        PF_ASSERT_ALWAYS(header_is(
            &res, "Access-Control-Allow-Methods", "GET, HEAD, OPTIONS"
        ));
        pstrhttp_response_free(&res);
    }

    /* Without CORS, or without a route, or not a preflight. */
    {
        struct pstrhttp_header h[] = { ORIGIN_A, ACRM("GET") };
        send(srv, "OPTIONS", "/public", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 405);
        PF_ASSERT_ALWAYS(header_is(&res, "Allow", "GET, HEAD"));
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", NULL));
        pstrhttp_response_free(&res);

        send(srv, "OPTIONS", "/api/nothing", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 404);
        pstrhttp_response_free(&res);

        send(srv, "OPTIONS", "/api/items", h, 1, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 405);
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_cors_actual(int seed, int i) {
    pstrhttp_t *srv = build(init_cors, 0);
    struct pstrhttp_response res;
    (void)seed, (void)i;

    {
        struct pstrhttp_header h[] = { ORIGIN_A,
                                       { "Authorization", "Bearer t" } };
        send(srv, "GET", "/api/items", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 200);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Origin", "https://a.example")
        );
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Credentials", "true")
        );
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Expose-Headers", "X-Total")
        );
        PF_ASSERT_ALWAYS(header_is(&res, "Vary", "Origin"));
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Methods", NULL));
        pstrhttp_response_free(&res);

        /* Errors keep the headers, so the page can read them. */
        send(srv, "GET", "/api/items", h, 1, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 401);
        PF_ASSERT_ALWAYS(
            header_is(&res, "Access-Control-Allow-Origin", "https://a.example")
        );
        pstrhttp_response_free(&res);

        /* Origins compare whole. */
        h[0].value = "https://a.example.evil";
        send(srv, "GET", "/api/items", h, 2, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 200);
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", NULL));
        PF_ASSERT_ALWAYS(header_is(&res, "Vary", "Origin"));
        pstrhttp_response_free(&res);

        send(srv, "GET", "/api/items", h + 1, 1, &res);
        PF_ASSERT_ALWAYS_EQ(res.status, 200);
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", NULL));
        PF_ASSERT_ALWAYS(header_is(&res, "Vary", NULL));
        pstrhttp_response_free(&res);
    }

    {
        struct pstrhttp_header h[] = { { "Origin", "null" } };
        send(srv, "GET", "/open/x", h, 1, &res);
        PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Origin", "*"));
        PF_ASSERT_ALWAYS(header_is(&res, "Vary", NULL));
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

/* CORS on the root: also unmatched requests. */
static int init_cors_root(pstrhttp_node_t *root, void *user) {
    static const char *const origins[] = { "https://a.example", NULL };
    struct pstrhttp_cors c = { .origins = origins };
    (void)user;

    pstrhttp_use_cors(root, &c);
    pstrhttp_use_cors(root, &c); /* Twice: headers only once */
    pstrhttp_route(root, PSTRHTTP_DELETE, "/r", h_text);
    return 0;
}

static int test_cors_root(int seed, int i) {
    pstrhttp_t *srv = build(init_cors_root, 0);
    struct pstrhttp_header h[] = { ORIGIN_A, ACRM("DELETE") };
    struct pstrhttp_response res;
    (void)seed, (void)i;

    send(srv, "OPTIONS", "/r", h, 2, &res);
    PF_ASSERT_ALWAYS_EQ(res.status, 204);
    PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Methods", "DELETE"));
    PF_ASSERT_ALWAYS(header_is(&res, "Access-Control-Allow-Headers", NULL));
    pstrhttp_response_free(&res);

    send(srv, "GET", "/missing", h, 1, &res);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    PF_ASSERT_ALWAYS(
        header_is(&res, "Access-Control-Allow-Origin", "https://a.example")
    );
    pstrhttp_response_free(&res);

    send(srv, "DELETE", "/r", h, 1, &res);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_NULL(
        strstr(pstrbuf(&res.headers), "Vary: Origin\r\nVary")
    );
    {
        const char *first = strstr(pstrbuf(&res.headers), "Access-Control-");
        PF_ASSERT_ALWAYS(first != NULL);
        PF_ASSERT_ALWAYS_NULL(strstr(first + 1, "Access-Control-"));
    }
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static const char *const *badOrigins;
static struct pstrhttp_cors badCors;

static int init_bad_cors(pstrhttp_node_t *root, void *user) {
    (void)user;
    badCors.origins = badOrigins;
    pstrhttp_use_cors(root, &badCors);
    return 0;
}

static int test_cors_invalid(int seed, int i) {
    static const char *const any[] = { "*", NULL };
    static const char *const none[] = { NULL };
    static const char *const empty[] = { "", NULL };
    static const char *const crlf[] = { "https://a\r\nX: y", NULL };
    static const char *const ok[] = { "https://a.example", NULL };
    struct {
        const char *const *origins;
        struct pstrhttp_cors cors;
    } cases[] = {
        { any, { .credentials = 1 } },
        { NULL, { 0 } },
        { none, { 0 } },
        { empty, { 0 } },
        { crlf, { 0 } },
        { ok, { .headers = "a\nb" } },
        { ok, { .exposeHeaders = "" } },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        struct test_log log = { 0 };
        int error = 0;
        pstrhttp_t *srv;

        badOrigins = cases[k].origins;
        badCors = cases[k].cors;
        srv = test_build(init_bad_cors, NULL, &log, &error);
        PF_ASSERT_ALWAYS_NULL(srv);
        PF_ASSERT_ALWAYS_EQ(error, EINVAL);
        PF_ASSERT_ALWAYS(strstr(log.first, "pstrhttp_use_cors") != NULL);
    }
    return PF_TEST_PASS;
}

/* clang-format off */
const pf_test_t security_tests[] = {
    { test_secure_equal, "secure_equal" },
    { test_bearer, "bearer" },
    { test_security_headers, "security_headers" },
    { test_security_headers_invalid, "security_headers_invalid" },
    { test_proxy_untrusted, "proxy_untrusted" },
    { test_proxy_x_forwarded, "proxy_x_forwarded" },
    { test_proxy_forwarded, "proxy_forwarded" },
    { test_rate_limit, "rate_limit" },
    { test_rate_limit_clients, "rate_limit_clients" },
    { test_rate_limit_refill, "rate_limit_refill" },
    { test_rate_limit_bound, "rate_limit_bound" },
    { test_rate_limit_threads, "rate_limit_threads" },
    { test_rate_limit_invalid, "rate_limit_invalid" },
    { test_cors_preflight, "cors_preflight" },
    { test_cors_actual, "cors_actual" },
    { test_cors_root, "cors_root" },
    { test_cors_invalid, "cors_invalid" },
    { 0 },
};
/* clang-format on */
