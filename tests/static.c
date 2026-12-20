/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Static file trees through dispatch: index pages and redirects,
    dotfiles, traversal attempts and the symlink policy.

    Fixture, under a temporary directory:
        root/index.html  root/a.txt  root/.secret  root/sp ace/index.html
        root/sub/index.html  root/sub/b.css  root/.hidden/x.txt
        root/noindex/  outside/secret.txt
        root/link-in -> a.txt  root/link-out -> ../outside/secret.txt
        root/dirlink -> ../outside
*/

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <stdio.h>
#include <string.h>

static char base[512];
static char root[600];
static bool symlinks; /** The platform let us create them */

static const char *const files[][2] = {
    { "root/index.html", "home" },
    { "root/a.txt", "A" },
    { "root/.secret", "s" },
    { "root/sp ace/index.html", "space" },
    { "root/sub/index.html", "subindex" },
    { "root/sub/b.css", "b{}" },
    { "root/.hidden/x.txt", "x" },
    { "outside/secret.txt", "outside" },
};
static const char *const dirs[] = {
    "root",         "root/sub",     "root/sp ace",
    "root/.hidden", "root/noindex", "outside",
};
static const char *const links[][2] = {
    { "a.txt", "root/link-in" },
    { "../outside/secret.txt", "root/link-out" },
    { "../outside", "root/dirlink" },
};

#define COUNT(a) (sizeof(a) / sizeof(*(a)))

static void at(char *out, size_t size, const char *name) {
    snprintf(out, size, "%s/%s", base, name);
}

static int setup(void) {
    char path[1024];

    if (test_tempdir(base, sizeof(base)))
        return -1;
    for (size_t k = 0; k < COUNT(dirs); k++) {
        at(path, sizeof(path), dirs[k]);
        if (pf_mkdir(path, 0755))
            return -1;
    }
    for (size_t k = 0; k < COUNT(files); k++) {
        at(path, sizeof(path), files[k][0]);
        if (pf_write_file(path, files[k][1], strlen(files[k][1]), 0))
            return -1;
    }

    symlinks = true;
    for (size_t k = 0; k < COUNT(links); k++) {
        at(path, sizeof(path), links[k][1]);
        if (pf_symlink(links[k][0], path))
            symlinks = false;
    }

    at(root, sizeof(root), "root");
    return 0;
}

static void teardown(void) {
    char path[1024];

    for (size_t k = 0; k < COUNT(links); k++) {
        at(path, sizeof(path), links[k][1]);
        pf_unlink(path);
    }
    for (size_t k = 0; k < COUNT(files); k++) {
        at(path, sizeof(path), files[k][0]);
        pf_unlink(path);
    }
    for (size_t k = COUNT(dirs); k-- > 0;) {
        at(path, sizeof(path), dirs[k]);
        pf_rmdir(path);
    }
    pf_rmdir(base);
}

static int mark(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "X-Hook", "ran");
    return PSTRHTTP_NEXT;
}

static int init_app(pstrhttp_node_t *app, void *user) {
    pstrhttp_node_t *s;
    (void)user;

    s = pstrhttp_static(app, "/s", root, PSTRHTTP_FILE_INDEX);
    pstrhttp_use(s, PSTRHTTP_PHASE_AFTER, mark);
    pstrhttp_static(app, "/dots", root, PSTRHTTP_FILE_DOTFILES);
    pstrhttp_static(app, "/follow", root, PSTRHTTP_FILE_SYMLINKS);
    pstrhttp_static(app, "/plain", root, 0);
    return 0;
}

static int fetch(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    struct pstrhttp_response *res
) {
    struct pstrhttp_request req = { .method = method, .url = url };
    return pstrhttp_dispatch(srv, &req, res);
}

/* Fetches `url` and checks the status, the body and `Location`. */
static bool expect(
    pstrhttp_t *srv,
    const char *url,
    int status,
    const char *body,
    const char *location
) {
    struct pstrhttp_response res;
    const char *loc;
    bool ok;

    if (fetch(srv, "GET", url, &res))
        return false;
    loc = test_header(&res, "Location");
    ok = res.status == status && (!body || test_body_is(&res, body))
        && (location ? loc && strcmp(loc, location) == 0 : true);
    if (!ok)
        pf_test_log(
            "%s: %d \"%.*s\" %s",
            url,
            res.status,
            (int)pstrlen(&res.body),
            pstrbuf(&res.body),
            loc ? loc : "-"
        );
    pstrhttp_response_free(&res);
    return ok;
}

static pstrhttp_t *open_app(void) {
    int error = 0;

    if (setup())
        return NULL;
    return test_build(init_app, NULL, NULL, &error);
}

static void close_app(pstrhttp_t *srv) {
    test_free(srv);
    teardown();
}

static int test_serving(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS(expect(srv, "/s/a.txt", 200, "A", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/sub/b.css", 200, "b{}", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/", 200, "home", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/sub/", 200, "subindex", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/sp%20ace/", 200, "space", NULL));

    /* Directories get their slash, query kept, path re-encoded. */
    PF_ASSERT_ALWAYS(expect(srv, "/s", 301, NULL, "/s/"));
    PF_ASSERT_ALWAYS(expect(srv, "/s?x=1&y", 301, NULL, "/s/?x=1&y"));
    PF_ASSERT_ALWAYS(expect(srv, "/s/sub", 301, NULL, "/s/sub/"));
    PF_ASSERT_ALWAYS(expect(srv, "/s/sp%20ace", 301, NULL, "/s/sp%20ace/"));
    /* Never a protocol-relative location. */
    PF_ASSERT_ALWAYS(expect(srv, "//s", 301, NULL, "/s/"));
    PF_ASSERT_ALWAYS(expect(srv, "/s//sub", 301, NULL, "/s/sub/"));

    PF_ASSERT_ALWAYS(expect(srv, "/s/noindex/", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/nope", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/a.txt/x", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/plain/", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/plain/sub/", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/plain/a.txt", 200, "A", NULL));

    /* The node's hooks run; type, HEAD and ranges come from files. */
    PF_ASSERT_ALWAYS_EQ(fetch(srv, "GET", "/s/a.txt", &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-Hook"), "ran");
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Content-Type"), "text/plain; charset=utf-8"
    );
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(fetch(srv, "HEAD", "/s/a.txt", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "1");
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(fetch(srv, "POST", "/s/a.txt", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 405);
    pstrhttp_response_free(&res);

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_hostile(int seed, int i) {
    static const char *const urls[] = {
        "/s/.secret",
        "/s/.hidden/x.txt",
        "/s/sub/../.secret",
        "/s/%2esecret",
        "/s/%2e%2e/outside/secret.txt",
        "/s/../outside/secret.txt",
        "/s/../../../../etc/passwd",
        "/s/..%2f..%2foutside/secret.txt",
        "/s/sub%2f..%2f.secret",
        "/s/a:b",
        "/s/a%5Cb",
        "/s/sub%5C..%5Ca.txt",
        "/s/a.txt%00.html",
        "/s/%",
    };
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* Never 200: 404 from the tree, or 400/404 from normalization. */
    for (size_t k = 0; k < COUNT(urls); k++) {
        struct pstrhttp_response res;

        PF_ASSERT_ALWAYS_EQ(fetch(srv, "GET", urls[k], &res), 0);
        if (res.status != 404 && res.status != 400) {
            pf_test_log("%s: %d", urls[k], res.status);
            PF_ASSERT_ALWAYS(false);
        }
        pstrhttp_response_free(&res);
    }

    /* Dotfiles only where allowed. */
    PF_ASSERT_ALWAYS(expect(srv, "/dots/.secret", 200, "s", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/dots/.hidden/x.txt", 200, "x", NULL));

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_symlinks(int seed, int i) {
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    if (!symlinks) {
        close_app(srv);
        return pf_test_skip("can't create symlinks here");
    }

    /* Links inside the tree are fine; leaving it is not. */
    PF_ASSERT_ALWAYS(expect(srv, "/s/link-in", 200, "A", NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/link-out", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/s/dirlink/secret.txt", 404, NULL, NULL));
    PF_ASSERT_ALWAYS(expect(srv, "/plain/link-out", 404, NULL, NULL));

    /* Unless allowed. */
    PF_ASSERT_ALWAYS(expect(srv, "/follow/link-out", 200, "outside", NULL));
    PF_ASSERT_ALWAYS(
        expect(srv, "/follow/dirlink/secret.txt", 200, "outside", NULL)
    );

    close_app(srv);
    return PF_TEST_PASS;
}

const pf_test_t static_tests[] = {
    { test_serving, "serving" },
    { test_hostile, "hostile" },
    { test_symlinks, "symlinks" },
    { 0 },
};
