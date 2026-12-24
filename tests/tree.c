/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Builders, sticky errors, keyed values and their destructors. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <errno.h>
#include <pstring/pstring.h>
#include <string.h>

PSTRHTTP_KEY(static, KEY_A, "a");
PSTRHTTP_KEY(static, KEY_B, "b");

static int handler(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return PSTRHTTP_END;
}

/* ------------------------------------------------------------------------ */

static int init_sticky(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *bad, *after;
    (void)user;

    bad = pstrhttp_route(root, PSTRHTTP_GET, "/a", NULL);
    PF_ASSERT_ALWAYS_EQ(bad->kind, PSTRHTTP__NODE_DEAD);

    /* Everything after the first error is ignored, including calls on
       the dead node. */
    after = pstrhttp_group(root, "/ok");
    PF_ASSERT_ALWAYS_EQ(after->kind, PSTRHTTP__NODE_DEAD);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_use(bad, PSTRHTTP_PHASE_BEFORE, handler), EINVAL
    );
    PF_ASSERT_ALWAYS(pstrhttp_route(bad, PSTRHTTP_GET, "/x", handler) == bad);
    PF_ASSERT_ALWAYS_NULL(pstrhttp_route(NULL, PSTRHTTP_GET, "/x", handler));
    return 0;
}

static int test_sticky_error(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(test_build(init_sticky, NULL, &log, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS_EQ(log.count, 1);
    PF_ASSERT_ALWAYS(strstr(log.first, "pstrhttp_route") != NULL);
    PF_ASSERT_ALWAYS(strstr(log.first, "no handler") != NULL);
    return PF_TEST_PASS;
}

static int init_route_child(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *route = pstrhttp_route(root, PSTRHTTP_GET, "/a", handler);
    (void)user;
    pstrhttp_group(route, "/b");
    return 0;
}

static int init_bad_methods(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, 0, "/a", handler);
    return 0;
}

static int init_bad_pattern(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_group(root, "/files/*rest");
    return 0;
}

static int test_builder_errors(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(test_build(init_route_child, NULL, &log, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(strstr(log.first, "at /a") != NULL);

    PF_ASSERT_ALWAYS_NULL(test_build(init_bad_methods, NULL, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);

    PF_ASSERT_ALWAYS_NULL(test_build(init_bad_pattern, NULL, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */

struct mount_state {
    int calls;
    pstrhttp_node_t *group;
    int result;
};

static int mount_init(pstrhttp_node_t *group, void *user) {
    struct mount_state *st = user;
    st->calls++;
    st->group = group;
    pstrhttp_route(group, PSTRHTTP_GET, "/x", handler);
    return st->result;
}

static int init_mount(pstrhttp_node_t *root, void *user) {
    pstrhttp_mount(root, "/mod", mount_init, user);
    return 0;
}

static int test_mount(int seed, int i) {
    struct mount_state st = { 0 };
    pstrhttp_t *srv;
    int error = 0;
    (void)seed, (void)i;

    srv = test_build(init_mount, &st, NULL, &error);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(st.calls, 1);
    PF_ASSERT_ALWAYS_EQ(st.group->kind, PSTRHTTP__NODE_GROUP);
    PF_ASSERT_ALWAYS(pstrequals(&st.group->prefix, "/mod", 0) == PSTRING_TRUE);
    test_free(srv);

    st = (struct mount_state) { .result = EACCES };
    PF_ASSERT_ALWAYS_NULL(test_build(init_mount, &st, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EACCES);

    st = (struct mount_state) { .result = -5 };
    PF_ASSERT_ALWAYS_NULL(test_build(init_mount, &st, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    return PF_TEST_PASS;
}

static int init_table(pstrhttp_node_t *root, void *user) {
    static const struct pstrhttp_route_def defs[] = {
        { PSTRHTTP_GET, "/a", handler, "get-a" },
        { PSTRHTTP_POST, "/a", handler, NULL },
        { 0 },
    };
    (void)user;
    return pstrhttp_routes(pstrhttp_group(root, "/t"), defs);
}

static int test_routes_table(int seed, int i) {
    pstrhttp_t *srv;
    int error = 0, routes = 0;
    (void)seed, (void)i;

    srv = test_build(init_table, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    VECFOREACH(srv->nodes, it) {
        pstrhttp_node_t *n = *it;
        if (n->kind != PSTRHTTP__NODE_ROUTE)
            continue;
        if (routes++ == 0) {
            PF_ASSERT_ALWAYS_EQ(n->methods, PSTRHTTP_GET);
            PF_ASSERT_ALWAYS(pstrequals(&n->name, "get-a", 0) == PSTRING_TRUE);
        } else {
            PF_ASSERT_ALWAYS_EQ(n->methods, PSTRHTTP_POST);
            PF_ASSERT_ALWAYS_EQ(pstrlen(&n->name), 0);
        }
    }
    PF_ASSERT_ALWAYS_EQ(routes, 2);
    test_free(srv);
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */

static char freed[16];
static size_t freedCount;

static void record_free(void *value) {
    if (freedCount < sizeof(freed))
        freed[freedCount++] = *(char *)value;
}

static char vRoot = 'r', vGroup = 'g', vRoute = 'x', vOld = 'o';

static int init_values(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t **out = user, *group, *route;

    pstrhttp_set(root, &KEY_A, &vRoot, record_free);
    group = pstrhttp_group(root, "/g");
    pstrhttp_set(group, &KEY_B, &vOld, record_free);
    pstrhttp_set(group, &KEY_B, &vGroup, record_free); /* replaces vOld */
    route = pstrhttp_route(group, PSTRHTTP_GET, "/r", handler);
    pstrhttp_set(route, &KEY_A, &vRoute, record_free);
    pstrhttp_require(group, &KEY_A);
    out[0] = group;
    out[1] = route;
    return 0;
}

static int test_values(int seed, int i) {
    pstrhttp_node_t *nodes[2];
    pstrhttp_t *srv;
    int error = 0;
    void **v;
    (void)seed, (void)i;

    freedCount = 0;
    srv = test_build(init_values, nodes, NULL, &error);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* The replaced value was freed right away. */
    PF_ASSERT_ALWAYS_EQ(freedCount, 1);
    PF_ASSERT_ALWAYS_EQ(freed[0], 'o');

    /* Lookups walk up the tree; the nearest value wins. */
    PF_ASSERT_ALWAYS(pstrhttp_lookup(nodes[1], &KEY_A) == &vRoute);
    PF_ASSERT_ALWAYS(pstrhttp_lookup(nodes[1], &KEY_B) == &vGroup);
    PF_ASSERT_ALWAYS(pstrhttp_lookup(nodes[0], &KEY_A) == &vRoot);
    PF_ASSERT_ALWAYS_NULL(pstrhttp_lookup(pstrhttp_root(srv), &KEY_B));

    /* The compiled route has the same view. */
    v = dictptr(nodes[1]->compiled->values, &(pstrhttp__key) { &KEY_A });
    PF_ASSERT_ALWAYS(v && *v == &vRoute);

    /* The tree is read-only now: builders are ignored. */
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_group(pstrhttp_root(srv), "/late")->kind, PSTRHTTP__NODE_DEAD
    );
    PF_ASSERT_ALWAYS_EQ(srv->error, 0);

    /* Destructors run children first. */
    test_free(srv);
    PF_ASSERT_ALWAYS_EQ(freedCount, 4);
    PF_ASSERT_ALWAYS_MEM_EQ(freed, "oxgr", 4);
    return PF_TEST_PASS;
}

static int init_set_fails(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_set(root, NULL, &vRoot, record_free);
    pstrhttp_set(root, &KEY_A, &vGroup, record_free); /* ignored, freed */
    return 0;
}

static int test_set_failure_frees(int seed, int i) {
    int error = 0;
    (void)seed, (void)i;

    freedCount = 0;
    PF_ASSERT_ALWAYS_NULL(test_build(init_set_fails, NULL, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS_EQ(freedCount, 2);
    PF_ASSERT_ALWAYS_MEM_EQ(freed, "rg", 2);
    return PF_TEST_PASS;
}

static int init_required_missing(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *group = pstrhttp_group(root, "/g");
    (void)user;
    pstrhttp_require(group, &KEY_B);
    pstrhttp_route(group, PSTRHTTP_GET, "/r", handler);
    return 0;
}

static int test_required_missing(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(
        test_build(init_required_missing, NULL, &log, &error)
    );
    PF_ASSERT_ALWAYS_EQ(error, EINVAL);
    PF_ASSERT_ALWAYS(strstr(log.first, "\"b\"") != NULL);
    PF_ASSERT_ALWAYS(strstr(log.first, "/g/r") != NULL);
    return PF_TEST_PASS;
}

static void check_path(const pstrhttp_node_t *node, const char *want) {
    pstring_t path = { 0 };

    PF_ASSERT_ALWAYS_EQ(pstrcats(&path, "x", 1), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_node_path(node, &path), 0);
    PF_ASSERT_ALWAYS(pstrequals(&path, want, 0) == PSTRING_TRUE);
    pstrfree(&path);
}

static int init_node_path(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *api = pstrhttp_group(root, "api/");
    pstrhttp_node_t *none = pstrhttp_group(api, NULL);
    pstrhttp_node_t *route;
    (void)user;

    route = pstrhttp_route(none, PSTRHTTP_GET, "//users/:id", handler);
    check_path(root, "x/");
    check_path(pstrhttp_group(root, ""), "x/");
    check_path(api, "x/api");
    check_path(none, "x/api");
    check_path(route, "x/api/users/:id");
    PF_ASSERT_ALWAYS_EQ(pstrhttp_node_path(NULL, NULL), EINVAL);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_node_path(root, NULL), EINVAL);
    return 0;
}

static int test_node_path(int seed, int i) {
    int error = 0;
    pstrhttp_t *srv = test_build(init_node_path, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    test_free(srv);
    return PF_TEST_PASS;
}

static int init_fail(pstrhttp_node_t *root, void *user) {
    (void)user;
    PF_ASSERT_ALWAYS_EQ(pstrhttp_fail(NULL, EIO, "nothing"), EIO);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_fail(root, ENOENT, "no '%s'", "x"), ENOENT);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_fail(root, -1, "second"), EINVAL);
    return 0; /* Fails anyway */
}

static int test_fail(int seed, int i) {
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_NULL(test_build(init_fail, NULL, &log, &error));
    PF_ASSERT_ALWAYS_EQ(error, ENOENT);
    PF_ASSERT_ALWAYS_EQ(log.count, 1);
    PF_ASSERT_ALWAYS(strcmp(log.first, "no 'x'") == 0);
    return PF_TEST_PASS;
}

const pf_test_t tree_tests[] = {
    { test_sticky_error, "sticky_error" },
    { test_builder_errors, "builder_errors" },
    { test_mount, "mount" },
    { test_routes_table, "routes_table" },
    { test_values, "values" },
    { test_set_failure_frees, "set_failure_frees" },
    { test_required_missing, "required_missing" },
    { test_node_path, "node_path" },
    { test_fail, "fail" },
    { 0 },
};
