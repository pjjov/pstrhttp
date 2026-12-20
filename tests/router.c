/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Route compilation and matching. */

#include "tests.h"

#include "core/ctx.h"
#include "core/path.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"

#include <errno.h>
#include <string.h>

static int h_users(pstrhttp_ctx_t *c) { return (void)c, 1; }
static int h_user(pstrhttp_ctx_t *c) { return (void)c, 2; }
static int h_new(pstrhttp_ctx_t *c) { return (void)c, 3; }
static int h_create(pstrhttp_ctx_t *c) { return (void)c, 4; }
static int h_deep(pstrhttp_ctx_t *c) { return (void)c, 5; }
static int h_param_d(pstrhttp_ctx_t *c) { return (void)c, 6; }
static int h_files(pstrhttp_ctx_t *c) { return (void)c, 7; }
static int h_root(pstrhttp_ctx_t *c) { return (void)c, 8; }

static int init_api(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *api, *users;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/", h_root);

    api = pstrhttp_group(root, "/api/");
    users = pstrhttp_group(pstrhttp_group(api, "v1"), "users");
    pstrhttp_route(users, PSTRHTTP_GET, "", h_users);
    pstrhttp_route(users, PSTRHTTP_POST, "/", h_create);
    pstrhttp_route(users, PSTRHTTP_GET | PSTRHTTP_PUT, "/:id", h_user);
    pstrhttp_route(users, PSTRHTTP_GET, "/new", h_new);

    pstrhttp_route(root, PSTRHTTP_GET, "/a/b/c", h_deep);
    pstrhttp_route(root, PSTRHTTP_GET, "/a/:x/d", h_param_d);
    pstrhttp_route(root, PSTRHTTP_GET, "/files/:owner/*rest", h_files);
    pstrhttp_static(root, "/assets", "/srv/assets", 0);
    return 0;
}

struct result {
    int rc;
    int handler; /* return value of the handler, 0 for none */
    unsigned allowed;
    size_t count;
    pstring_t params[8];
    const struct pstrhttp__route *route;
};

static struct result lookup(
    pstrhttp_t *srv, unsigned method, const char *path
) {
    struct result r = { 0 };
    struct pstrhttp__match m;
    char norm[128];
    size_t len;
    pstring_t p;

    PF_ASSERT_ALWAYS(srv->maxParams <= 8);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp__path_normalize(norm, &len, path, strlen(path)), 0
    );
    pstrwrapb(&p, norm, len, len);

    r.rc = pstrhttp__router_match(srv, method, &p, r.params, &m);
    r.allowed = m.allowed;
    r.count = m.paramCount;
    r.route = m.route;
    if (m.route && m.route->node->handler)
        r.handler = m.route->node->handler(NULL);

    /* Params point into `norm`, which goes away: copy them out. */
    static char keep[8][64];
    for (size_t k = 0; k < r.count; k++) {
        size_t n = pstrlen(&r.params[k]);
        PF_ASSERT_ALWAYS(n < 64);
        memcpy(keep[k], pstrbuf(&r.params[k]), n);
        keep[k][n] = '\0';
        pstrwrapb(&r.params[k], keep[k], n, n);
    }
    return r;
}

static bool param_is(const struct result *r, size_t i, const char *value) {
    return i < r->count && pstrequals(&r->params[i], value, 0) == PSTRING_TRUE;
}

static int test_match(int seed, int i) {
    pstrhttp_t *srv;
    struct result r;
    int error = 0;
    (void)seed, (void)i;

    srv = test_build(init_api, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    r = lookup(srv, PSTRHTTP_GET, "/");
    PF_ASSERT_ALWAYS_EQ(r.handler, 8);

    /* Group prefixes join regardless of slashes. */
    r = lookup(srv, PSTRHTTP_GET, "/api/v1/users");
    PF_ASSERT_ALWAYS_EQ(r.handler, 1);
    r = lookup(srv, PSTRHTTP_GET, "/api/v1/users/");
    PF_ASSERT_ALWAYS_EQ(r.handler, 1);
    r = lookup(srv, PSTRHTTP_POST, "/api/v1/users");
    PF_ASSERT_ALWAYS_EQ(r.handler, 4);

    /* Static segments win over parameters. */
    r = lookup(srv, PSTRHTTP_GET, "/api/v1/users/new");
    PF_ASSERT_ALWAYS_EQ(r.handler, 3);
    PF_ASSERT_ALWAYS_EQ(r.count, 0);

    r = lookup(srv, PSTRHTTP_PUT, "/api/v1/users/42");
    PF_ASSERT_ALWAYS_EQ(r.handler, 2);
    PF_ASSERT_ALWAYS(param_is(&r, 0, "42"));
    PF_ASSERT_ALWAYS(
        pstrequals(vecptr(r.route->params, 0), "id", 0) == PSTRING_TRUE
    );

    /* A static match that fails deeper backtracks into the parameter. */
    r = lookup(srv, PSTRHTTP_GET, "/a/b/c");
    PF_ASSERT_ALWAYS_EQ(r.handler, 5);
    r = lookup(srv, PSTRHTTP_GET, "/a/b/d");
    PF_ASSERT_ALWAYS_EQ(r.handler, 6);
    PF_ASSERT_ALWAYS(param_is(&r, 0, "b"));

    /* `*rest` takes the remainder, including nothing. */
    r = lookup(srv, PSTRHTTP_GET, "/files/ana/docs/a%20b.txt");
    PF_ASSERT_ALWAYS_EQ(r.handler, 7);
    PF_ASSERT_ALWAYS(param_is(&r, 0, "ana"));
    PF_ASSERT_ALWAYS(param_is(&r, 1, "docs/a b.txt"));
    r = lookup(srv, PSTRHTTP_GET, "/files/ana");
    PF_ASSERT_ALWAYS_EQ(r.handler, 7);
    PF_ASSERT_ALWAYS(param_is(&r, 1, ""));

    /* Static file trees capture "path". */
    r = lookup(srv, PSTRHTTP_GET, "/assets/css/site.css");
    PF_ASSERT_ALWAYS_EQ(r.rc, 0);
    PF_ASSERT_ALWAYS_EQ(r.route->node->kind, PSTRHTTP__NODE_STATIC);
    PF_ASSERT_ALWAYS(param_is(&r, 0, "css/site.css"));
    PF_ASSERT_ALWAYS(
        pstrequals(&r.route->pattern, "/assets/*path", 0) == PSTRING_TRUE
    );

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_not_found_and_methods(int seed, int i) {
    pstrhttp_t *srv;
    struct result r;
    int error = 0;
    (void)seed, (void)i;

    srv = test_build(init_api, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    r = lookup(srv, PSTRHTTP_GET, "/nope");
    PF_ASSERT_ALWAYS_EQ(r.rc, ENOENT);
    PF_ASSERT_ALWAYS_EQ(r.allowed, 0);

    r = lookup(srv, PSTRHTTP_GET, "/api/v1");
    PF_ASSERT_ALWAYS_EQ(r.rc, ENOENT);
    PF_ASSERT_ALWAYS_EQ(r.allowed, 0);

    /* 405: the path exists with other methods. */
    r = lookup(srv, PSTRHTTP_DELETE, "/api/v1/users");
    PF_ASSERT_ALWAYS_EQ(r.rc, ENOENT);
    PF_ASSERT_ALWAYS_EQ(
        r.allowed, PSTRHTTP_GET | PSTRHTTP_HEAD | PSTRHTTP_POST
    );

    /* HEAD falls back to GET. */
    r = lookup(srv, PSTRHTTP_HEAD, "/api/v1/users/7");
    PF_ASSERT_ALWAYS_EQ(r.handler, 2);
    PF_ASSERT_ALWAYS(param_is(&r, 0, "7"));

    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */

static int init_conflict(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET | PSTRHTTP_POST, "/u/:id", h_user);
    pstrhttp_route(root, PSTRHTTP_DELETE, "/u/:name", h_user); /* fine */
    pstrhttp_route(pstrhttp_group(root, "/u"), PSTRHTTP_POST, ":x", h_user);
    return 0;
}

static int init_duplicate_param(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(pstrhttp_group(root, "/:id"), PSTRHTTP_GET, "/:id", h_user);
    return 0;
}

static int test_compile_errors(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(test_build(init_conflict, NULL, &log, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(strstr(log.first, "conflicts") != NULL);
    PF_ASSERT_ALWAYS(strstr(log.first, "/u/:x") != NULL);

    memset(&log, 0, sizeof(log));
    PF_ASSERT_ALWAYS_NULL(test_build(init_duplicate_param, NULL, &log, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(strstr(log.first, "\"id\" twice") != NULL);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */

static int hk1(pstrhttp_ctx_t *c) { return (void)c, 0; }
static int hk2(pstrhttp_ctx_t *c) { return (void)c, 0; }
static int hk3(pstrhttp_ctx_t *c) { return (void)c, 0; }
static int hk4(pstrhttp_ctx_t *c) { return (void)c, 0; }

static int init_hooks(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g, *r;
    (void)user;

    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, hk1);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, hk1);
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, hk1);

    g = pstrhttp_group(root, "/g");
    pstrhttp_use(g, PSTRHTTP_PHASE_BEFORE, hk2);
    pstrhttp_use(g, PSTRHTTP_PHASE_BEFORE, hk3);
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, hk2);
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, hk3);
    pstrhttp_body_limit(g, 10);

    r = pstrhttp_route(g, PSTRHTTP_GET, "/r", h_users);
    pstrhttp_use(r, PSTRHTTP_PHASE_BEFORE, hk4);
    pstrhttp_use(r, PSTRHTTP_PHASE_AFTER, hk4);
    pstrhttp_use(r, PSTRHTTP_PHASE_ERROR, hk4);
    return 0;
}

static bool hooks_are(vec(pstrhttp__step) v, pstrhttp_fn **expected, size_t n) {
    if (veclen(v) != n)
        return false;
    for (size_t k = 0; k < n; k++)
        if (vecget(v, k).hook.fn != expected[k])
            return false;
    return true;
}

static int test_hook_order(int seed, int i) {
    pstrhttp_fn *before[] = { hk1, hk2, hk3, hk4 };
    pstrhttp_fn *after[] = { hk4, hk2, hk3, hk1 };
    pstrhttp_fn *error[] = { hk4, hk1 };
    pstrhttp_fn *rootOnly[] = { hk1 };
    struct result r;
    pstrhttp_t *srv;
    int err = 0;
    (void)seed, (void)i;

    srv = test_build(init_hooks, NULL, NULL, &err);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    r = lookup(srv, PSTRHTTP_GET, "/g/r");
    PF_ASSERT_ALWAYS_NOT_NULL(r.route);
    PF_ASSERT_ALWAYS(hooks_are(r.route->before, before, 4));
    PF_ASSERT_ALWAYS(hooks_are(r.route->after, after, 4));
    PF_ASSERT_ALWAYS(hooks_are(r.route->error, error, 2));
    PF_ASSERT_ALWAYS_EQ(r.route->bodyLimit, 10);

    /* Unmatched requests only run the root's hooks. */
    PF_ASSERT_ALWAYS_NULL(srv->unmatched.node);
    PF_ASSERT_ALWAYS(hooks_are(srv->unmatched.before, rootOnly, 1));
    PF_ASSERT_ALWAYS(hooks_are(srv->unmatched.after, rootOnly, 1));
    PF_ASSERT_ALWAYS_EQ(srv->unmatched.bodyLimit, PSTRHTTP__DEFAULT_MAX_BODY);

    test_free(srv);
    return PF_TEST_PASS;
}

const pf_test_t router_tests[] = {
    { test_match, "match" },
    { test_not_found_and_methods, "not_found_and_methods" },
    { test_compile_errors, "compile_errors" },
    { test_hook_order, "hook_order" },
    { 0 },
};
