/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTML templates: sets, layouts, rendering, errors and htmx. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/http/template.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

struct user {
    pstring_t name;
    int age;
};

static int user_fields(pserde_t *s, void *value) {
    struct user *u = value;
    return pserde_pstring(s, "name", &u->name) || pserde_int(s, "age", &u->age);
}

static struct user ana(void) {
    struct user u = { .age = 30 };
    pstrwrap(&u.name, "<Ana>", 0, 0);
    return u;
}

static const struct pstrhttp_template_def defs[] = {
    { "main", "[{{site}}|{{>content}}]" },
    { "admin", "admin({{>content}})" },
    { "user", "{{>name}} {{age}}" },
    { "name", "{{name}}" },
    { "count", "+{{age}}" },
    { "broken", "text {{>missing}}" },
    { "loop", "{{>loop}}" },
    { "orphan", "{{>content}}" },
    { "errors/404", "404 {{reason}}: {{message}}" },
    { "errors/error", "{{status}} {{message}}" },
    { 0 },
};

/* ---- Handlers ---- */

static int site(pstrhttp_ctx_t *ctx) {
    pstrobj_t *vars = pstrhttp_template_vars(ctx);

    PF_ASSERT_ALWAYS(vars && vars == pstrhttp_template_vars(ctx));
    if (pstrobj_copy_string(pstrobj_dict_puts(vars, "site", 0), "S&S", 0)
        || pstrobj_copy_string(pstrobj_dict_puts(vars, "name", 0), "var", 0))
        return -ENOMEM;
    return PSTRHTTP_NEXT;
}

static int show(pstrhttp_ctx_t *ctx) {
    struct user u = ana();
    return pstrhttp_render(ctx, 201, NULL, user_fields, &u);
}

static int only_vars(pstrhttp_ctx_t *ctx) {
    return pstrhttp_render(ctx, 200, "name", NULL, NULL);
}

static int several(pstrhttp_ctx_t *ctx) {
    struct user u = ana();
    int rc = pstrhttp_render(ctx, 200, "user", user_fields, &u);

    if (rc < 0)
        return rc;
    /* Without values, the ones of the first template are gone. */
    rc = pstrhttp_render_add(ctx, "count", user_fields, &u);
    return rc < 0 ? rc : pstrhttp_render_add(ctx, "count", NULL, NULL);
}

static int typed(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Content-Type", "text/x-other");
    return only_vars(ctx);
}

/* Renders the template named by the query. */
static int named(pstrhttp_ctx_t *ctx) {
    const pstring_t *t = pstrhttp_query(ctx, "t", 0);
    char name[64];

    snprintf(name, sizeof(name), "%.*s", (int)pstrlen(t), pstrbuf(t));
    return pstrhttp_render(ctx, 200, name, NULL, NULL);
}

static int add_broken(pstrhttp_ctx_t *ctx) {
    int rc;

    pstrhttp_send(ctx, 200, "text/html", "kept", 4);
    rc = pstrhttp_render_add(ctx, "broken", NULL, NULL);
    PF_ASSERT_ALWAYS(rc < 0);
    return PSTRHTTP_END;
}

static int deny(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Content-Type", "application/json");
    return pstrhttp_throw(ctx, 403, "<no>");
}

static int fail_errno(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return -EIO;
}

static int init(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_templates t = { .defs = defs, .layout = "main" };
    pstrhttp_node_t *g;

    t.fragment = user ? pstrhttp_htmx_fragment : NULL;
    pstrhttp_use_templates(root, &t);
    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, site);
    pstrhttp_template(pstrhttp_route(root, PSTRHTTP_GET, "/u", show), "user");
    pstrhttp_route(root, PSTRHTTP_GET, "/vars", only_vars);
    pstrhttp_route(root, PSTRHTTP_GET, "/several", several);
    pstrhttp_route(root, PSTRHTTP_GET, "/typed", typed);
    pstrhttp_route(root, PSTRHTTP_GET, "/named", named);
    pstrhttp_route(root, PSTRHTTP_GET, "/unset", show);
    pstrhttp_route(root, PSTRHTTP_GET, "/add-broken", add_broken);

    g = pstrhttp_group(root, "/admin");
    pstrhttp_layout(g, "admin");
    pstrhttp_route(g, PSTRHTTP_GET, "/", only_vars);
    g = pstrhttp_group(root, "/bare");
    pstrhttp_layout(g, NULL);
    pstrhttp_route(g, PSTRHTTP_GET, "/", only_vars);

    g = pstrhttp_group(root, "/errors");
    pstrhttp_route(g, PSTRHTTP_GET, "/deny", deny);
    pstrhttp_route(g, PSTRHTTP_GET, "/errno", fail_errno);
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, pstrhttp_template_errors);
    return 0;
}

/* Fetches `url` and checks the status and body. */
static void expect(
    pstrhttp_t *srv, const char *url, int status, const char *body
) {
    struct pstrhttp_response res;

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", url, NULL, &res), 0);
    if (res.status != status || !test_body_is(&res, body))
        pf_test_log(
            "%s: %d %.*s",
            url,
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body)
        );
    PF_ASSERT_ALWAYS_EQ(res.status, status);
    PF_ASSERT_ALWAYS(test_body_is(&res, body));
    pstrhttp_response_free(&res);
}

/* ---- Tests ---- */

static int test_render(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/u", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    /* Fields win over vars, which the layout sees too. */
    PF_ASSERT_ALWAYS(test_body_is(&res, "[S&amp;S|&lt;Ana&gt; 30]"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "text/html; charset=utf-8")
        == 0
    );
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "Vary"));
    pstrhttp_response_free(&res);

    expect(srv, "/vars", 200, "[S&amp;S|var]");
    expect(srv, "/several", 200, "[S&amp;S|&lt;Ana&gt; 30]+30+");
    expect(srv, "/admin", 200, "admin(var)");
    expect(srv, "/bare", 200, "var");

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/typed", NULL, &res), 0);
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "text/x-other") == 0
    );
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_failures(int seed, int i) {
    static const char internal[] = "[S&amp;S|500 Internal Server Error]";
    struct test_log log = { 0 };
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, &log, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    /* Nothing of the page that failed is left. */
    expect(srv, "/named?t=broken", 500, internal);
    PF_ASSERT_ALWAYS(strstr(log.first, "missing") != NULL);
    expect(srv, "/named?t=loop", 500, internal);
    expect(srv, "/named?t=nope", 500, internal);
    expect(srv, "/unset", 500, internal);
    expect(srv, "/bare", 200, "var");
    expect(srv, "/add-broken", 200, "kept");

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_errors(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    expect(srv, "/nope", 404, "[S&amp;S|404 Not Found: Not Found]");
    expect(srv, "/errors/errno", 500, "[S&amp;S|500 Internal Server Error]");

    PF_ASSERT_ALWAYS_EQ(
        test_request(srv, "GET", "/errors/deny", NULL, &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 403);
    PF_ASSERT_ALWAYS(test_body_is(&res, "[S&amp;S|403 &lt;no&gt;]"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "text/html; charset=utf-8")
        == 0
    );
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

/* Without templates for errors, or any at all, the default is sent. */
static int init_plain(pstrhttp_node_t *root, void *user) {
    static const struct pstrhttp_template_def few[] = {
        { "errors/404", "{{>missing}}" }, { 0 }
    };
    struct pstrhttp_templates t = { .defs = few };

    if (user)
        pstrhttp_use_templates(root, &t);
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, pstrhttp_template_errors);
    pstrhttp_route(root, PSTRHTTP_GET, "/deny", deny);
    pstrhttp_route(root, PSTRHTTP_GET, "/render", only_vars);
    return 0;
}

static int test_errors_default(int seed, int i) {
    (void)seed, (void)i;

    for (int k = 0; k < 2; k++) {
        int error = 0;
        pstrhttp_t *srv = test_build(init_plain, k ? &k : NULL, NULL, &error);

        PF_ASSERT_ALWAYS_EQ(error, 0);
        expect(srv, "/deny", 403, "<no>");
        expect(srv, "/nope", 404, "Not Found");
        expect(srv, "/render", 500, "Internal Server Error");
        test_free(srv);
    }
    return PF_TEST_PASS;
}

static int test_htmx(int seed, int i) {
    static const struct {
        struct pstrhttp_header headers[3];
        bool page;
    } cases[] = {
        { { { 0 } }, true },
        { { { "HX-Request", "true" } }, false },
        { { { "HX-Request", "false" } }, true },
        { { { "HX-Boosted", "true" } }, true },
        { { { "HX-Request", "true" }, { "HX-Boosted", "true" } }, true },
        { { { "HX-Request", "true" }, { "HX-Request-Type", "partial" } },
          false },
        { { { "HX-Request", "true" }, { "HX-Request-Type", "full" } }, true },
        { { { "HX-Request", "true" },
            { "HX-Request-Type", "partial" },
            { "HX-Boosted", "true" } },
          false },
        { { { "HX-Request", "true" },
            { "HX-History-Restore-Request", "true" } },
          true },
    };
    int error = 0, on = 1;
    pstrhttp_t *srv = test_build(init, &on, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        static const char *const urls[] = { "/vars", "/nope" };

        for (size_t u = 0; u < 2; u++) {
            struct pstrhttp_request req = {
                .url = urls[u],
                .headers = cases[k].headers,
            };
            struct pstrhttp_response res;

            while (req.headerCount < 3 && req.headers[req.headerCount].name)
                req.headerCount++;
            PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
            PF_ASSERT_ALWAYS_EQ(res.status, u ? 404 : 200);
            PF_ASSERT_ALWAYS_EQ(pstrbuf(&res.body)[0] == '[', cases[k].page);
            PF_ASSERT_ALWAYS(
                strstr(test_header(&res, "Vary"), "HX-Request") != NULL
            );
            pstrhttp_response_free(&res);
        }
    }

    /* The page fails after it added `Vary`, then the error page does. */
    {
        struct pstrhttp_response res;
        const char *first;

        PF_ASSERT_ALWAYS_EQ(
            test_request(srv, "GET", "/named?t=broken", NULL, &res), 0
        );
        PF_ASSERT_ALWAYS_EQ(res.status, 500);
        first = strstr(pstrbuf(&res.headers), "Vary:");
        PF_ASSERT_ALWAYS(first && !strstr(first + 1, "Vary:"));
        pstrhttp_response_free(&res);
    }

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_buffer(int seed, int i) {
    struct user u = ana();
    pstring_t out = { 0 };
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    const pstrhttp_node_t *root = pstrhttp_root(srv);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    PF_ASSERT_ALWAYS_EQ(pstrcats(&out, "> ", 2), 0);
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_template_buffer(root, "user", user_fields, &u, &out), 0
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_template_buffer(root, "nope", NULL, NULL, &out), ENOENT
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_template_buffer(root, "broken", NULL, NULL, &out), EINVAL
    );
    PF_ASSERT_ALWAYS_EQ(
        pstrhttp_template_buffer(root, "orphan", NULL, NULL, &out), EINVAL
    );
    PF_ASSERT_ALWAYS(pstrequals(&out, "> &lt;Ana&gt; 30", 0) == PSTRING_TRUE);

    pstrfree(&out);
    test_free(srv);
    return PF_TEST_PASS;
}

/* ---- Initialization errors ---- */

struct bad {
    struct pstrhttp_templates options;
    const char *route;
    int error;
    const char *message;
};

static int init_bad(pstrhttp_node_t *root, void *user) {
    const struct bad *b = user;

    if (b->options.dir || b->options.defs || !b->route)
        pstrhttp_use_templates(root, &b->options);
    if (b->route)
        pstrhttp_template(
            pstrhttp_route(root, PSTRHTTP_GET, "/", only_vars), b->route
        );
    return 0;
}

static int test_init_errors(int seed, int i) {
    static const struct pstrhttp_template_def
        syntax[] = { { "a/b", "{{#x}}" }, { 0 } },
        reserved[] = { { "content", "" }, { 0 } },
        twice[] = { { "x", "" }, { "y", "" }, { "x", "" }, { 0 } },
        fine[] = { { "x", "" }, { 0 } };
    static struct bad cases[] = {
        { { 0 }, NULL, EINVAL, "no templates" },
        { { .defs = syntax }, NULL, EINVAL, "'a/b': " },
        { { .defs = reserved }, NULL, EINVAL, "reserved" },
        { { .defs = twice }, NULL, EEXIST, "'x': defined twice" },
        { { .defs = fine, .layout = "z" }, NULL, ENOENT, "'z': not found" },
        { { .defs = fine }, "z", ENOENT, "'z': not found" },
        { { 0 }, "z", ENOENT, "no templates were added" },
        { { .dir = "no/such/dir" }, NULL, ENOENT, "directory" },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        struct test_log log = { 0 };
        int error = 0;

        PF_ASSERT_ALWAYS_NULL(test_build(init_bad, &cases[k], &log, &error));
        pf_test_log("%s", log.first);
        PF_ASSERT_ALWAYS_EQ(error, cases[k].error);
        PF_ASSERT_ALWAYS(strstr(log.first, cases[k].message) != NULL);
    }
    return PF_TEST_PASS;
}

/* ---- Directories ---- */

static char base[256];

static void put(const char *name, const char *text) {
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", base, name);
    PF_ASSERT_ALWAYS_EQ(pf_write_file(path, text, strlen(text), 0), 0);
}

static void drop(const char *name) {
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", base, name);
    if (pf_unlink(path))
        pf_rmdir(path);
}

/* A module with templates of its own, below those of the application. */
static int init_dir(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_templates outer = { .defs = defs,
                                        .layout = "main",
                                        .strict = 1 };
    struct pstrhttp_templates inner = { .dir = base, .reload = user != NULL };
    pstrhttp_node_t *module;

    pstrhttp_use_templates(root, &outer);
    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, site);
    pstrhttp_route(root, PSTRHTTP_GET, "/out", named);
    module = pstrhttp_group(root, "/in");
    pstrhttp_use_templates(module, &inner);
    pstrhttp_route(module, PSTRHTTP_GET, "/", named);
    return 0;
}

static int test_directory(int seed, int i) {
    char sub[512];
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(test_tempdir(base, sizeof(base)), 0);
    snprintf(sub, sizeof(sub), "%s/users", base);
    PF_ASSERT_ALWAYS_EQ(pf_mkdir(sub, 0755), 0);
    put("users/list.html", "{{>users/row}}{{>users/row}}");
    put("users/row.html", "<{{name}}>");
    put("name.html", "inner");
    put("strict.html", "{{nothing}}");
    put(".hidden.html", "{{#");
    put("notes.txt", "{{#");

    for (int reload = 0; reload < 2; reload++) {
        int error = 0;
        pstrhttp_t *srv = test_build(
            init_dir, reload ? &reload : NULL, NULL, &error
        );

        PF_ASSERT_ALWAYS_EQ(error, 0);
        expect(srv, "/in?t=users/list", 200, "[S&amp;S|<var><var>]");
        /* The nearest set wins, and the ones above are still there. */
        expect(srv, "/in?t=name", 200, "[S&amp;S|inner]");
        expect(srv, "/out?t=name", 200, "[S&amp;S|var]");
        expect(srv, "/in?t=errors/404", 500, "Internal Server Error");
        expect(srv, "/in?t=strict", 500, "Internal Server Error");
        expect(srv, "/out?t=users/list", 500, "Internal Server Error");

        put("users/row.html", "new");
        expect(
            srv,
            "/in?t=users/list",
            200,
            reload ? "[S&amp;S|newnew]" : "[S&amp;S|<var><var>]"
        );
        if (reload) {
            put("users/row.html", "{{#");
            expect(srv, "/in?t=users/list", 500, "Internal Server Error");
            drop("users/row.html");
            expect(srv, "/in?t=users/list", 500, "Internal Server Error");
        }
        put("users/row.html", "<{{name}}>");
        expect(srv, "/in?t=users/list", 200, "[S&amp;S|<var><var>]");
        test_free(srv);
    }

    drop("users/list.html");
    drop("users/row.html");
    drop("users");
    drop("name.html");
    drop("strict.html");
    drop(".hidden.html");
    drop("notes.txt");
    pf_rmdir(base);
    return PF_TEST_PASS;
}

const pf_test_t template_tests[] = {
    { test_render, "render" },
    { test_failures, "failures" },
    { test_errors, "errors" },
    { test_errors_default, "errors_default" },
    { test_htmx, "htmx" },
    { test_buffer, "buffer" },
    { test_init_errors, "init_errors" },
    { test_directory, "directory" },
    { 0 },
};
