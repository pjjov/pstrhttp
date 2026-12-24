/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  File responses through dispatch: validators, conditional and range
    requests, content types and download headers. Files live in a
    temporary directory under the working directory. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/dirent.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Fixture                                                                  */
/* ------------------------------------------------------------------------ */

static char dir[512];

static const char download_name[] = "na\xc3\xafve \"q\".bin";

static int make_file(const char *name, const char *data) {
    char path[768];

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return pf_write_file(path, data, strlen(data), 0);
}

static void remove_file(const char *name) {
    char path[768];

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    pf_unlink(path);
}

/* Makes a unique directory under the system's temporary directory. */
int test_tempdir(char *out, size_t size) {
    const char *base = getenv("TMPDIR");

    if (!base)
        base = getenv("TEMP");
    if (!base)
        base = getenv("TMP");
    snprintf(out, size, "%s/pstrhttp-XXXXXX", base ? base : ".");
    return pf_mkdtemp(out) ? 0 : -1;
}

static int setup(void) {
    if (test_tempdir(dir, sizeof(dir)))
        return -1;
    return make_file("hello.txt", "0123456789")
        || make_file("page.HTML", "<p>hi</p>") || make_file("noext", "x")
        || make_file("empty.txt", "") || make_file(download_name, "data");
}

static void teardown(void) {
    remove_file("hello.txt");
    remove_file("page.HTML");
    remove_file("noext");
    remove_file("empty.txt");
    remove_file(download_name);
    pf_rmdir(dir);
}

/* ------------------------------------------------------------------------ */
/* App                                                                      */
/* ------------------------------------------------------------------------ */

static int serve(pstrhttp_ctx_t *ctx, const char *name, unsigned flags) {
    char path[768];

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return pstrhttp_send_file(ctx, path, flags);
}

static int file_handler(pstrhttp_ctx_t *ctx) {
    const pstring_t *name = pstrhttp_param(ctx, "name");
    char buf[128];

    snprintf(buf, sizeof(buf), "%.*s", (int)pstrlen(name), pstrbuf(name));
    return serve(ctx, buf, 0);
}

static int download(pstrhttp_ctx_t *ctx) {
    return serve(
        ctx, download_name, PSTRHTTP_FILE_DOWNLOAD | PSTRHTTP_FILE_IMMUTABLE
    );
}

static int directory(pstrhttp_ctx_t *ctx) { return serve(ctx, "", 0); }

static int open_hello(void) {
    char path[768];

    snprintf(path, sizeof(path), "%s/hello.txt", dir);
    return pf_open(path, PF_O_RDONLY | PF_O_CLOEXEC, 0);
}

static int fd_handler(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send_fd(ctx, open_hello(), 2, 3, "text/x");
}

/* The first 8 of 10 bytes, with the tag from the query. */
static int fd_range(pstrhttp_ctx_t *ctx) {
    const pstring_t *weak = pstrhttp_query(ctx, "weak", 0);
    int rc = pstrhttp_etag(ctx, weak ? "W/\"v1\"" : "\"v1\"");

    if (!rc)
        rc = -pstrhttp_attachment(ctx, "dir/a \"b\".txt");
    return rc ? rc : pstrhttp_send_fd_range(ctx, open_hello(), 8, "text/x");
}

static int fd_range_bad(pstrhttp_ctx_t *ctx) {
    if (pstrhttp_send_fd_range(ctx, -1, 1, NULL) != -EINVAL
        || pstrhttp_attachment(ctx, NULL) != EINVAL)
        return pstrhttp_throw(ctx, 409, "accepted");
    return pstrhttp_send_fd_range(ctx, open_hello(), -1, NULL);
}

static int fd_bad(pstrhttp_ctx_t *ctx) {
    /* Both fail; the second closes its descriptor. */
    int rc = pstrhttp_send_fd(ctx, -1, 0, 1, NULL);
    if (rc != -EINVAL)
        return pstrhttp_throw(ctx, 500, "first: %d", rc);
    return pstrhttp_send_fd(ctx, open_hello(), -1, 1, NULL);
}

static int fd_then_text(pstrhttp_ctx_t *ctx) {
    pstrhttp_send_fd(ctx, open_hello(), 0, 10, NULL);
    return pstrhttp_send(ctx, 200, NULL, "text", 4); /* Replaces the file */
}

static int fail_after(pstrhttp_ctx_t *ctx) {
    return pstrhttp_throw(ctx, 409, "conflict");
}

static int tagged(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_etag(ctx, "W/\"v1\"");
    return rc ? rc : pstrhttp_send(ctx, 200, NULL, "text", 4);
}

static int bad_tags(pstrhttp_ctx_t *ctx) {
    static const char *const bad[] = { "",         "v1",      "\"v1",
                                       "\"a\"b\"", "\"a b\"", "w/\"v1\"" };

    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        if (pstrhttp_etag(ctx, bad[i]) != -EINVAL)
            return pstrhttp_throw(ctx, 500, "%s", bad[i]);
    }
    return pstrhttp_send(ctx, 200, NULL, "ok", 2);
}

/* After the response was made. */
static int tag_after(pstrhttp_ctx_t *ctx) {
    return pstrhttp_etag(ctx, "\"v2\"");
}

static int init_app(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/file/:name", file_handler);
    pstrhttp_route(root, PSTRHTTP_GET, "/download", download);
    pstrhttp_route(root, PSTRHTTP_GET, "/dir", directory);
    pstrhttp_route(root, PSTRHTTP_GET, "/fd", fd_handler);
    pstrhttp_route(root, PSTRHTTP_GET, "/fd-bad", fd_bad);
    pstrhttp_route(root, PSTRHTTP_GET, "/fd-range", fd_range);
    pstrhttp_route(root, PSTRHTTP_GET, "/fd-range-bad", fd_range_bad);
    pstrhttp_route(root, PSTRHTTP_GET, "/fd-text", fd_then_text);

    pstrhttp_route(root, PSTRHTTP_ANY, "/tagged", tagged);
    pstrhttp_route(root, PSTRHTTP_GET, "/bad-tags", bad_tags);
    g = pstrhttp_group(root, "/after");
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, tag_after);
    pstrhttp_route(g, PSTRHTTP_GET, "/fd", fd_handler);

    g = pstrhttp_group(root, "/failing");
    pstrhttp_use(g, PSTRHTTP_PHASE_AFTER, fail_after);
    pstrhttp_route(g, PSTRHTTP_GET, "/fd", fd_handler);
    return 0;
}

/* GET (or `method`) with up to two headers. */
static int get(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const char *n1,
    const char *v1,
    const char *n2,
    const char *v2,
    struct pstrhttp_response *res
) {
    struct pstrhttp_header h[2] = { { n1, v1 }, { n2, v2 } };
    struct pstrhttp_request req = {
        .method = method,
        .url = url,
        .headers = h,
        .headerCount = n2 ? 2
            : n1          ? 1
                          : 0,
    };
    return pstrhttp_dispatch(srv, &req, res);
}

#define GET(url, res) get(srv, NULL, url, NULL, NULL, NULL, NULL, res)
#define GET1(url, n, v, res) get(srv, NULL, url, n, v, NULL, NULL, res)

/* Expects `status` and, if not NULL, the body. */
static bool reply_is(
    struct pstrhttp_response *res, int status, const char *body
) {
    bool ok = res->status == status && (!body || test_body_is(res, body));

    if (!ok)
        pf_test_log(
            "got %d \"%.*s\"",
            res->status,
            (int)pstrlen(&res->body),
            pstrbuf(&res->body)
        );
    pstrhttp_response_free(res);
    return ok;
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

/* Open descriptors, from /proc on Linux; -1 elsewhere. */
static int count_fds(void) {
    pf_dir_t *d = pf_opendir("/proc/self/fd");
    int n = 0;

    if (!d)
        return -1;
    while (pf_readdir(d))
        n++;
    pf_closedir(d);
    return n;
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

static int test_full(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    const char *v;
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(GET("/file/hello.txt", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "0123456789"));
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Content-Type"), "text/plain; charset=utf-8"
    );
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Accept-Ranges"), "bytes");
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "10");
    v = test_header(&res, "ETag");
    PF_ASSERT_ALWAYS(v && v[0] == '"' && v[strlen(v) - 1] == '"');
    v = test_header(&res, "Last-Modified");
    PF_ASSERT_ALWAYS(v && strlen(v) == 29 && strcmp(v + 25, " GMT") == 0);
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "Content-Range"));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        get(srv, "HEAD", "/file/hello.txt", NULL, NULL, NULL, NULL, &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "10");
    PF_ASSERT_ALWAYS_EQ(pstrlen(&res.body), 0);
    pstrhttp_response_free(&res);

    /* Content types. */
    PF_ASSERT_ALWAYS_EQ(GET("/file/page.HTML", &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Content-Type"), "text/html; charset=utf-8"
    );
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(GET("/file/noext", &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Content-Type"), "application/octet-stream"
    );
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(GET("/file/empty.txt", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "0");
    pstrhttp_response_free(&res);

    /* Missing files and directories fail the handler. */
    PF_ASSERT_ALWAYS_EQ(GET("/file/nope", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 500, NULL));
    PF_ASSERT_ALWAYS_EQ(GET("/dir", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 500, NULL));

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_ranges(int seed, int i) {
    static const struct {
        const char *range;
        int status;
        const char *body;
        const char *contentRange;
    } cases[] = {
        { "bytes=2-4", 206, "234", "bytes 2-4/10" },
        { "bytes=7-", 206, "789", "bytes 7-9/10" },
        { "bytes=-3", 206, "789", "bytes 7-9/10" },
        { "bytes=-30", 206, "0123456789", "bytes 0-9/10" },
        { "bytes=5-100", 206, "56789", "bytes 5-9/10" },
        { "BYTES=1-1", 206, "1", "bytes 1-1/10" },
        { "bytes=0-0", 206, "0", "bytes 0-0/10" },
        { "bytes=10-", 416, "", "bytes */10" },
        { "bytes=-0", 416, "", "bytes */10" },
        /* Ignored: the whole file. */
        { "bytes=1-2,4-5", 200, "0123456789", NULL },
        { "bytes=4-2", 200, "0123456789", NULL },
        { "items=1-2", 200, "0123456789", NULL },
        { "bytes=a-b", 200, "0123456789", NULL },
        { "bytes=-", 200, "0123456789", NULL },
        { "bytes= 1-2", 200, "0123456789", NULL },
        { "bytes=99999999999999999999-", 200, "0123456789", NULL },
        { "bytes", 200, "0123456789", NULL },
    };
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        const char *cr;

        PF_ASSERT_ALWAYS_EQ(
            GET1("/file/hello.txt", "Range", cases[k].range, &res), 0
        );
        cr = test_header(&res, "Content-Range");
        if (res.status != cases[k].status || !test_body_is(&res, cases[k].body)
            || (cases[k].contentRange ? !cr || strcmp(cr, cases[k].contentRange)
                                      : cr != NULL)) {
            pf_test_log("%s: %d %s", cases[k].range, res.status, cr ? cr : "-");
            PF_ASSERT_ALWAYS(false);
        }
        pstrhttp_response_free(&res);
    }

    /* HEAD ignores ranges; empty files can't satisfy any. */
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            "HEAD",
            "/file/hello.txt",
            "Range",
            "bytes=1-2",
            NULL,
            NULL,
            &res),
        0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Length"), "10");
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(GET1("/file/empty.txt", "Range", "bytes=0-", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 416, ""));

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_conditional(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    char etag[64], weak[72], list[96], date[64];
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(GET("/file/hello.txt", &res), 0);
    snprintf(etag, sizeof(etag), "%s", test_header(&res, "ETag"));
    snprintf(date, sizeof(date), "%s", test_header(&res, "Last-Modified"));
    pstrhttp_response_free(&res);
    snprintf(weak, sizeof(weak), "W/%s", etag);
    snprintf(list, sizeof(list), "\"x\", W/\"y\" ,%s", etag);

    /* If-None-Match, weak comparison. */
    const char *matching[] = { etag, weak, list, "*" };
    for (size_t k = 0; k < 4; k++) {
        PF_ASSERT_ALWAYS_EQ(
            GET1("/file/hello.txt", "If-None-Match", matching[k], &res), 0
        );
        PF_ASSERT_ALWAYS_EQ(res.status, 304);
        PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "ETag"), etag);
        PF_ASSERT_ALWAYS_EQ(pstrlen(&res.body), 0);
        PF_ASSERT_ALWAYS_NULL(test_header(&res, "Content-Type"));
        pstrhttp_response_free(&res);
    }
    const char *other[] = { "\"other\"", "garbage", "\"unterminated", "" };
    for (size_t k = 0; k < 4; k++) {
        PF_ASSERT_ALWAYS_EQ(
            GET1("/file/hello.txt", "If-None-Match", other[k], &res), 0
        );
        PF_ASSERT_ALWAYS(reply_is(&res, 200, "0123456789"));
    }

    /* If-Modified-Since, only without If-None-Match. */
    PF_ASSERT_ALWAYS_EQ(
        GET1("/file/hello.txt", "If-Modified-Since", date, &res), 0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 304, ""));
    PF_ASSERT_ALWAYS_EQ(
        GET1(
            "/file/hello.txt",
            "If-Modified-Since",
            "Thu, 01 Jan 1970 00:00:00 GMT",
            &res
        ),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, NULL));
    PF_ASSERT_ALWAYS_EQ(
        GET1("/file/hello.txt", "If-Modified-Since", "yesterday", &res), 0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, NULL));
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            NULL,
            "/file/hello.txt",
            "If-None-Match",
            "\"other\"",
            "If-Modified-Since",
            date,
            &res),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, NULL));

    /* If-Range: strong ETag or the exact date. */
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            NULL,
            "/file/hello.txt",
            "Range",
            "bytes=1-2",
            "If-Range",
            etag,
            &res),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 206, "12"));
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            NULL,
            "/file/hello.txt",
            "Range",
            "bytes=1-2",
            "If-Range",
            date,
            &res),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 206, "12"));
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            NULL,
            "/file/hello.txt",
            "Range",
            "bytes=1-2",
            "If-Range",
            weak,
            &res),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "0123456789"));
    PF_ASSERT_ALWAYS_EQ(
        get(srv,
            NULL,
            "/file/hello.txt",
            "Range",
            "bytes=1-2",
            "If-Range",
            "Thu, 01 Jan 1970 00:00:00 GMT",
            &res),
        0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "0123456789"));

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_download_and_fd(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_EQ(GET("/download", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "data"));
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Content-Disposition"),
        "attachment; filename=\"na__ve _q_.bin\"; "
        "filename*=UTF-8''na%C3%AFve%20%22q%22.bin"
    );
    PF_ASSERT_ALWAYS_STR_EQ(
        test_header(&res, "Cache-Control"),
        "public, max-age=31536000, immutable"
    );
    pstrhttp_response_free(&res);

    /* No descriptor is left open, whatever happens to the body. */
    int fds = count_fds();

    PF_ASSERT_ALWAYS_EQ(GET("/fd", &res), 0);
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Content-Type"), "text/x");
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "234"));
    PF_ASSERT_ALWAYS_EQ(GET("/fd-bad", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 500, "Internal Server Error"));
    PF_ASSERT_ALWAYS_EQ(GET("/fd-text", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "text"));

    /* A failure after send_fd renders the error instead of the file. */
    PF_ASSERT_ALWAYS_EQ(GET("/failing/fd", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 409, "conflict"));
    for (int k = 0; k < 3; k++) {
        PF_ASSERT_ALWAYS_EQ(
            GET1("/file/hello.txt", "Range", "bytes=50-", &res), 0
        );
        PF_ASSERT_ALWAYS(reply_is(&res, 416, ""));
        PF_ASSERT_ALWAYS_EQ(
            GET1("/file/hello.txt", "If-None-Match", "*", &res), 0
        );
        PF_ASSERT_ALWAYS(reply_is(&res, 304, ""));
        PF_ASSERT_ALWAYS_EQ(GET("/dir", &res), 0);
        PF_ASSERT_ALWAYS(reply_is(&res, 500, NULL));
    }
    PF_ASSERT_ALWAYS_EQ(count_fds(), fds);

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_fd_range(int seed, int i) {
    static const struct {
        const char *url, *range, *condition;
        int status;
        const char *body, *contentRange;
    } cases[] = {
        { "/fd-range", NULL, NULL, 200, "01234567", NULL },
        { "/fd-range", "bytes=2-4", NULL, 206, "234", "bytes 2-4/8" },
        { "/fd-range", "bytes=6-", "\"v1\"", 206, "67", "bytes 6-7/8" },
        { "/fd-range", "bytes=8-", NULL, 416, "", "bytes */8" },
        { "/fd-range", "bytes=1-", "\"v2\"", 200, "01234567", NULL },
        /* No date is known, and weak tags don't promise the same bytes. */
        { "/fd-range",
          "bytes=1-",
          "Thu, 01 Jan 1970 00:00:00 GMT",
          200,
          "01234567",
          NULL },
        { "/fd-range?weak=1", "bytes=1-", "W/\"v1\"", 200, "01234567", NULL },
        { "/fd-range?weak=1", "bytes=1-1", NULL, 206, "1", "bytes 1-1/8" },
    };
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    int fds;
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    fds = count_fds();
    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        const char *range = cases[k].range, *condition = cases[k].condition;
        const char *got;

        PF_ASSERT_ALWAYS_EQ(
            get(srv,
                NULL,
                cases[k].url,
                range ? "Range" : NULL,
                range,
                condition ? "If-Range" : NULL,
                condition,
                &res),
            0
        );
        got = test_header(&res, "Content-Range");
        if (cases[k].contentRange)
            PF_ASSERT_ALWAYS_STR_EQ(got, cases[k].contentRange);
        else
            PF_ASSERT_ALWAYS_NULL(got);
        PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "Accept-Ranges"), "bytes");
        PF_ASSERT_ALWAYS_STR_EQ(
            test_header(&res, "Content-Disposition"),
            "attachment; filename=\"a _b_.txt\"; "
            "filename*=UTF-8''a%20%22b%22.txt"
        );
        PF_ASSERT_ALWAYS(reply_is(&res, cases[k].status, cases[k].body));
    }
    PF_ASSERT_ALWAYS_EQ(GET1("/fd-range", "If-None-Match", "\"v1\"", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 304, ""));
    PF_ASSERT_ALWAYS_EQ(GET("/fd-range-bad", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 500, NULL));
    PF_ASSERT_ALWAYS_EQ(count_fds(), fds);

    close_app(srv);
    return PF_TEST_PASS;
}

static int test_etag(int seed, int i) {
    static const char *const matching[] = {
        "\"v1\"", "W/\"v1\"", "\"x\", W/\"v1\"", "*"
    };
    static const char *const other[] = { "\"v2\"", "v1", "" };
    struct pstrhttp_response res;
    pstrhttp_t *srv = open_app();
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    for (size_t k = 0; k < 4; k++) {
        PF_ASSERT_ALWAYS_EQ(
            GET1("/tagged", "If-None-Match", matching[k], &res), 0
        );
        PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "ETag"), "W/\"v1\"");
        PF_ASSERT_ALWAYS_NULL(test_header(&res, "Content-Type"));
        PF_ASSERT_ALWAYS(reply_is(&res, 304, ""));
    }
    for (size_t k = 0; k < 3; k++) {
        PF_ASSERT_ALWAYS_EQ(
            GET1("/tagged", "If-None-Match", other[k], &res), 0
        );
        PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "ETag"), "W/\"v1\"");
        PF_ASSERT_ALWAYS(reply_is(&res, 200, "text"));
    }
    PF_ASSERT_ALWAYS_EQ(
        get(srv, "POST", "/tagged", "If-None-Match", "*", NULL, NULL, &res), 0
    );
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "text"));
    PF_ASSERT_ALWAYS_EQ(GET("/bad-tags", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "ok"));

    /* Replaces a body, also of a file. */
    PF_ASSERT_ALWAYS_EQ(GET1("/after/fd", "If-None-Match", "\"v2\"", &res), 0);
    PF_ASSERT_ALWAYS_NULL(test_header(&res, "Content-Type"));
    PF_ASSERT_ALWAYS(reply_is(&res, 304, ""));
    PF_ASSERT_ALWAYS_EQ(GET("/after/fd", &res), 0);
    PF_ASSERT_ALWAYS(reply_is(&res, 200, "234"));

    close_app(srv);
    return PF_TEST_PASS;
}

const pf_test_t file_tests[] = {
    { test_full, "full" },
    { test_ranges, "ranges" },
    { test_conditional, "conditional" },
    { test_etag, "etag" },
    { test_download_and_fd, "download_and_fd" },
    { test_fd_range, "fd_range" },
    { 0 },
};
