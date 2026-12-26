/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Compressed responses: which ones, their headers and their content. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/accept.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/* ---- Accept lists ---- */

static int test_accept_list(int seed, int i) {
    static const struct {
        const char *text, *expect;
    } cases[] = {
        { "", "" },
        { "gzip", "gzip=1000 " },
        { " gzip ;q=0.5 , br", "gzip=500 br=1000 " },
        { "a;level=1;Q=0.123, b; q=1.000", "a=123 b=1000 " },
        { "a;q=0, b;q=0., c;q=1.", "a=0 b=0 c=1000 " },
        /* Invalid qualities drop their element. */
        { "a;q=2, b;q=1.001, c;q=, d;q=x, e;q=0.1234, f;q=-1, ok", "ok=1000 " },
        { "a;q, b;x;y=2, ;q=1, ,,", "a=1000 b=1000 =1000 " },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        const char *in = cases[k].text, *end = in + strlen(in);
        struct pstrhttp__accept a;
        char out[128] = "";

        while (pstrhttp__next_accept(&in, end, &a))
            snprintf(
                out + strlen(out),
                sizeof(out) - strlen(out),
                "%.*s=%d ",
                (int)pstrlen(&a.name),
                pstrbuf(&a.name),
                a.quality
            );
        PF_ASSERT_ALWAYS_STR_EQ(out, cases[k].expect);
    }
    return PF_TEST_PASS;
}

#ifdef PSTRHTTP_HAS_ZLIB

    #include <zlib.h>

    /* Compresses well, but not to nothing. */
    #define SIZE 20000

static char text[SIZE];
static char noise[SIZE];
static char path[512];

static void fill(void) {
    unsigned n = 1;

    for (size_t k = 0; k < SIZE; k++) {
        n = n * 1103515245u + 12345u;
        text[k] = (char)('a' + ((n >> 16) & 3));
        noise[k] = (char)(n >> 16);
    }
}

/* ---- Handlers ---- */

static int plain(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, "text/html; charset=utf-8", text, SIZE);
}

static int tagged(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_etag(ctx, "\"v1\"");
    return rc != PSTRHTTP_NEXT ? rc : plain(ctx);
}

static int weak(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_etag(ctx, "W/\"v1\"");
    return rc != PSTRHTTP_NEXT ? rc : plain(ctx);
}

/* The type comes from the query. */
static int typed(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(
        ctx, 200, pstrbuf(pstrhttp_query(ctx, "t", 0)), text, SIZE
    );
}

static int sized(pstrhttp_ctx_t *ctx) {
    int64_t n = 0;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_param_int(ctx, "n", &n), 0);
    return pstrhttp_send(ctx, 200, NULL, text, (size_t)n);
}

static int random_text(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, noise, SIZE);
}

static int encoded(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Content-Encoding", "br");
    return plain(ctx);
}

static int secret(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Cache-Control", "private, no-transform");
    return plain(ctx);
}

static int varies(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "Vary", "Accept, accept-encoding");
    return plain(ctx);
}

static int file(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send_file(ctx, path, 0);
}

static int part(pstrhttp_ctx_t *ctx) {
    int fd = pf_open(path, PF_O_RDONLY | PF_O_CLOEXEC, 0);
    return pstrhttp_send_fd(ctx, fd, 100, 5000, "text/plain");
}

/* Announces more than the file has. */
static int cut(pstrhttp_ctx_t *ctx) {
    int fd = pf_open(path, PF_O_RDONLY | PF_O_CLOEXEC, 0);
    return pstrhttp_send_fd(ctx, fd, 0, SIZE + 1, "text/plain");
}

static int stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    pstrhttp_set_header(ctx, "Content-Type", "text/plain");
    pstrhttp_stream_write(s, text, SIZE);
    pstrhttp_stream_end(s);
    return PSTRHTTP_END;
}

static int deny(pstrhttp_ctx_t *ctx) {
    return pstrhttp_throw(ctx, 403, "%.*s", 3000, text);
}

static int empty(pstrhttp_ctx_t *ctx) {
    pstrhttp_status(ctx, 204);
    return PSTRHTTP_END;
}

/* An AFTER hook of the root, which runs last and still sees plain text. */
static int append(pstrhttp_ctx_t *ctx) {
    if (!pstrhttp_query(ctx, "append", 0))
        return PSTRHTTP_NEXT;
    PF_ASSERT_ALWAYS_EQ(pstrlen(pstrhttp_res_body(ctx)), SIZE);
    return pstrcats(pstrhttp_res_body(ctx), "END", 0) ? -ENOMEM : PSTRHTTP_NEXT;
}

static int init(pstrhttp_node_t *root, void *user) {
    static const struct pstrhttp_route_def routes[] = {
        { PSTRHTTP_GET, "/", plain, NULL },
        { PSTRHTTP_GET, "/tagged", tagged, NULL },
        { PSTRHTTP_GET, "/weak", weak, NULL },
        { PSTRHTTP_GET, "/typed", typed, NULL },
        { PSTRHTTP_GET, "/sized/:n", sized, NULL },
        { PSTRHTTP_GET, "/random", random_text, NULL },
        { PSTRHTTP_GET, "/encoded", encoded, NULL },
        { PSTRHTTP_GET, "/secret", secret, NULL },
        { PSTRHTTP_GET, "/varies", varies, NULL },
        { PSTRHTTP_GET, "/file", file, NULL },
        { PSTRHTTP_GET, "/part", part, NULL },
        { PSTRHTTP_GET, "/cut", cut, NULL },
        { PSTRHTTP_GET, "/stream", stream, NULL },
        { PSTRHTTP_GET, "/deny", deny, NULL },
        { PSTRHTTP_GET, "/empty", empty, NULL },
        { 0 },
    };
    struct pstrhttp_compression off = { .level = -1 };
    struct pstrhttp_compression own = { .minLength = 10, .maxLength = 3000 };
    pstrhttp_node_t *g;
    (void)user;

    pstrhttp_use_compression(root, NULL);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, append);
    pstrhttp_routes(root, routes);
    g = pstrhttp_group(root, "/off");
    pstrhttp_use_compression(g, &off);
    pstrhttp_route(g, PSTRHTTP_GET, "/", plain);
    g = pstrhttp_group(root, "/own");
    pstrhttp_use_compression(g, &own);
    pstrhttp_route(g, PSTRHTTP_GET, "/:n", sized);
    return 0;
}

/* ---- Requests ---- */

static pstrhttp_t *setup(void) {
    static const char name[] = "/page.txt";
    int error = 0;
    pstrhttp_t *srv;

    fill();
    PF_ASSERT_ALWAYS_EQ(test_tempdir(path, sizeof(path) - sizeof(name)), 0);
    strcat(path, name);
    PF_ASSERT_ALWAYS_EQ(pf_write_file(path, text, SIZE, 0), 0);
    srv = test_build(init, NULL, NULL, &error);
    PF_ASSERT_ALWAYS_EQ(error, 0);
    return srv;
}

static void teardown(pstrhttp_t *srv) {
    test_free(srv);
    pf_unlink(path);
    *strrchr(path, '/') = '\0';
    pf_rmdir(path);
}

/* Sends a request with `Accept-Encoding`, and one more header if `name` isn't
   NULL. */
static struct pstrhttp_response get(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const char *accept,
    const char *name,
    const char *value
) {
    struct pstrhttp_header headers[2] = {
        { "Accept-Encoding", accept ? accept : "" }, { name, value }
    };
    struct pstrhttp_request req = {
        .method = method,
        .url = url,
        .headers = accept ? headers : headers + 1,
        .headerCount = (size_t)(accept != NULL) + (name != NULL),
    };
    struct pstrhttp_response res;

    PF_ASSERT_ALWAYS_EQ(pstrhttp_dispatch(srv, &req, &res), 0);
    return res;
}

static bool has(
    const struct pstrhttp_response *res, const char *name, const char *value
) {
    const char *found = test_header(res, name);

    return value ? found && strcmp(found, value) == 0 : !found;
}

/* Checks that the body is `length` bytes of `expect` as gzip. */
static void check_gzip(
    const struct pstrhttp_response *res, const char *expect, size_t length
) {
    static char out[SIZE + 100];
    z_stream z = { 0 };

    PF_ASSERT_ALWAYS(has(res, "Content-Encoding", "gzip"));
    PF_ASSERT_ALWAYS(pstrlen(&res->body) < length);
    PF_ASSERT_ALWAYS_EQ(inflateInit2(&z, MAX_WBITS + 16), Z_OK);
    z.next_in = (z_const Bytef *)pstrbuf(&res->body);
    z.avail_in = (uInt)pstrlen(&res->body);
    z.next_out = (Bytef *)out;
    z.avail_out = sizeof(out);
    PF_ASSERT_ALWAYS_EQ(inflate(&z, Z_FINISH), Z_STREAM_END);
    PF_ASSERT_ALWAYS_EQ(z.avail_in, 0);
    PF_ASSERT_ALWAYS_EQ(z.total_out, length);
    PF_ASSERT_ALWAYS(memcmp(out, expect, length) == 0);
    inflateEnd(&z);
}

static void check_plain(const struct pstrhttp_response *res, size_t length) {
    PF_ASSERT_ALWAYS(!has(res, "Content-Encoding", "gzip"));
    PF_ASSERT_ALWAYS_EQ(pstrlen(&res->body), length);
}

/* ---- Tests ---- */

static int test_negotiation(int seed, int i) {
    static const struct {
        const char *accept;
        bool gzip;
    } cases[] = {
        { NULL, false },
        { "", false },
        { "gzip", true },
        { "GZip", true },
        { "x-gzip", true },
        { "gzip, deflate, br, zstd", true },
        { "br", false },
        { "*", true },
        { "*;q=0", false },
        { "gzip;q=0, *", false },
        { "gzip;q=0.001", true },
        { "identity, gzip;q=0.5", false },
        { "identity;q=0.5, gzip", true },
        { "gzip;q=7", false },
    };
    pstrhttp_t *srv = setup();
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        struct pstrhttp_response res = get(
            srv, "GET", "/", cases[k].accept, NULL, NULL
        );

        PF_ASSERT_ALWAYS_EQ(res.status, 200);
        PF_ASSERT_ALWAYS(has(&res, "Vary", "Accept-Encoding"));
        if (cases[k].gzip)
            check_gzip(&res, text, SIZE);
        else
            check_plain(&res, SIZE);
        pstrhttp_response_free(&res);
    }

    teardown(srv);
    return PF_TEST_PASS;
}

static int test_which(int seed, int i) {
    static const struct {
        const char *url;
        size_t length;
        bool gzip;
        const char *vary;
    } cases[] = {
        { "/typed?t=text/css", SIZE, true, "Accept-Encoding" },
        { "/typed?t=application/json%20;x=1", SIZE, true, "Accept-Encoding" },
        { "/typed?t=image/svg%2Bxml", SIZE, true, "Accept-Encoding" },
        { "/typed?t=application/ld%2BJSON", SIZE, true, "Accept-Encoding" },
        { "/typed?t=image/png", SIZE, false, NULL },
        { "/typed?t=application/gzip", SIZE, false, NULL },
        { "/typed?t=x", SIZE, false, NULL },
        { "/sized/0", 0, false, NULL },
        { "/sized/1023", 1023, false, NULL },
        { "/sized/1024", 1024, true, "Accept-Encoding" },
        { "/own/9", 9, false, NULL },
        { "/own/3000", 3000, true, "Accept-Encoding" },
        { "/own/3001", 3001, false, NULL },
        /* Too small to gain anything. */
        { "/own/10", 10, false, "Accept-Encoding" },
        { "/random", SIZE, false, "Accept-Encoding" },
        { "/encoded", SIZE, false, NULL },
        { "/secret", SIZE, false, NULL },
        { "/varies", SIZE, true, "Accept, accept-encoding" },
        { "/off", SIZE, false, NULL },
        { "/stream", SIZE, false, NULL },
        { "/deny", 3000, true, "Accept-Encoding" },
        { "/empty", 0, false, NULL },
        { "/file", SIZE, true, "Accept-Encoding" },
    };
    pstrhttp_t *srv = setup();
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        struct pstrhttp_response res = get(
            srv, "GET", cases[k].url, "gzip", NULL, NULL
        );

        if (has(&res, "Content-Encoding", "gzip") != cases[k].gzip
            || !has(&res, "Vary", cases[k].vary))
            pf_test_log("%s: %s", cases[k].url, pstrbuf(&res.headers));
        PF_ASSERT_ALWAYS(has(&res, "Vary", cases[k].vary));
        if (cases[k].gzip)
            check_gzip(&res, text, cases[k].length);
        else
            check_plain(&res, cases[k].length);
        pstrhttp_response_free(&res);
    }

    teardown(srv);
    return PF_TEST_PASS;
}

static int test_hooks(int seed, int i) {
    pstrhttp_t *srv = setup();
    struct pstrhttp_response res;
    static char expect[SIZE + 3];
    (void)seed, (void)i;

    memcpy(expect, text, SIZE);
    memcpy(expect + SIZE, "END", 3);
    res = get(srv, "GET", "/?append=1", "gzip", NULL, NULL);
    check_gzip(&res, expect, sizeof(expect));
    pstrhttp_response_free(&res);

    teardown(srv);
    return PF_TEST_PASS;
}

static int test_head(int seed, int i) {
    pstrhttp_t *srv = setup();
    struct pstrhttp_response a, b;
    char length[32];
    (void)seed, (void)i;

    a = get(srv, "GET", "/file", "gzip", NULL, NULL);
    b = get(srv, "HEAD", "/file", "gzip", NULL, NULL);
    PF_ASSERT_ALWAYS(has(&b, "Content-Encoding", "gzip"));
    PF_ASSERT_ALWAYS_EQ(pstrlen(&b.body), 0);
    snprintf(length, sizeof(length), "%zu", pstrlen(&a.body));
    PF_ASSERT_ALWAYS(has(&a, "Content-Length", length));
    PF_ASSERT_ALWAYS(has(&b, "Content-Length", length));
    pstrhttp_response_free(&a);
    pstrhttp_response_free(&b);

    teardown(srv);
    return PF_TEST_PASS;
}

static int test_validators(int seed, int i) {
    static const struct {
        const char *url, *accept, *match;
        int status;
        const char *etag;
    } cases[] = {
        { "/tagged", "gzip", NULL, 200, "W/\"v1\"" },
        { "/tagged", "br", NULL, 200, "\"v1\"" },
        { "/weak", "gzip", NULL, 200, "W/\"v1\"" },
        { "/tagged", "gzip", "W/\"v1\"", 304, "W/\"v1\"" },
        { "/tagged", "gzip", "\"v0\", W/\"v1\"", 304, "W/\"v1\"" },
        { "/tagged", "gzip", "\"v1\"", 304, "\"v1\"" },
        { "/tagged", "gzip", "*", 304, "\"v1\"" },
        { "/weak", "gzip", "W/\"v1\"", 304, "W/\"v1\"" },
        { "/tagged", "gzip", "\"v0\"", 200, "W/\"v1\"" },
    };
    pstrhttp_t *srv = setup();
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        struct pstrhttp_response res = get(
            srv,
            "GET",
            cases[k].url,
            cases[k].accept,
            cases[k].match ? "If-None-Match" : NULL,
            cases[k].match
        );

        PF_ASSERT_ALWAYS_EQ(res.status, cases[k].status);
        PF_ASSERT_ALWAYS(has(&res, "ETag", cases[k].etag));
        PF_ASSERT_ALWAYS(has(&res, "Vary", "Accept-Encoding"));
        pstrhttp_response_free(&res);
    }

    teardown(srv);
    return PF_TEST_PASS;
}

static int test_files(int seed, int i) {
    pstrhttp_t *srv = setup();
    struct pstrhttp_response res;
    (void)seed, (void)i;

    res = get(srv, "GET", "/file", "gzip", NULL, NULL);
    check_gzip(&res, text, SIZE);
    PF_ASSERT_ALWAYS(strncmp(test_header(&res, "ETag"), "W/\"", 3) == 0);
    PF_ASSERT_ALWAYS(has(&res, "Accept-Ranges", NULL));
    pstrhttp_response_free(&res);

    res = get(srv, "GET", "/file", NULL, NULL, NULL);
    check_plain(&res, SIZE);
    PF_ASSERT_ALWAYS(test_header(&res, "ETag")[0] == '"');
    PF_ASSERT_ALWAYS(has(&res, "Accept-Ranges", "bytes"));
    PF_ASSERT_ALWAYS(has(&res, "Vary", "Accept-Encoding"));
    pstrhttp_response_free(&res);

    /* Ranges are always plain. */
    res = get(srv, "GET", "/file", "gzip", "Range", "bytes=0-4999");
    PF_ASSERT_ALWAYS_EQ(res.status, 206);
    check_plain(&res, 5000);
    PF_ASSERT_ALWAYS(has(&res, "Vary", "Accept-Encoding"));
    pstrhttp_response_free(&res);

    res = get(srv, "GET", "/part", "gzip", NULL, NULL);
    check_gzip(&res, text + 100, 5000);
    pstrhttp_response_free(&res);

    /* Too short: reported as without compression. */
    res = get(srv, "GET", "/cut", "gzip", NULL, NULL);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    PF_ASSERT_ALWAYS(has(&res, "Content-Encoding", NULL));
    pstrhttp_response_free(&res);

    teardown(srv);
    return PF_TEST_PASS;
}

/* With workers the step is offloaded, also without any hook or handler. */
static int test_workers(int seed, int i) {
    struct pstrhttp_opt opt = { .init = init, .workers = 2, .port = 0 };
    pstrhttp_t *srv;
    (void)seed, (void)i;

    test_free(setup());
    opt.address = "127.0.0.1";
    srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS(srv != NULL);
    for (int k = 0; k < 50; k++) {
        struct pstrhttp_response res = get(
            srv, "GET", k % 2 ? "/file" : "/", "gzip", NULL, NULL
        );

        check_gzip(&res, text, SIZE);
        pstrhttp_response_free(&res);
        res = get(srv, "GET", "/nope", "gzip", NULL, NULL);
        PF_ASSERT_ALWAYS_EQ(res.status, 404);
        pstrhttp_response_free(&res);
    }
    pstrhttp_close(srv);
    teardown(NULL);
    return PF_TEST_PASS;
}

#endif /* PSTRHTTP_HAS_ZLIB */

static int init_options(pstrhttp_node_t *root, void *user) {
    pstrhttp_use_compression(root, user);
    return 0;
}

static int test_options(int seed, int i) {
    static struct pstrhttp_compression bad[] = { { .level = 10 },
                                                 { .level = -2 } };
    struct pstrhttp_compression off = { .level = -1 };
    struct test_log log = { 0 };
    int error = 0;
    (void)seed, (void)i;

    for (size_t k = 0; k < 2; k++) {
        PF_ASSERT_ALWAYS_NULL(test_build(init_options, &bad[k], &log, &error));
        PF_ASSERT_ALWAYS_EQ(error, EINVAL);
        PF_ASSERT_ALWAYS(strstr(log.first, "pstrhttp_use_compression") != NULL);
    }
    /* Turning it off works without zlib too. */
    test_free(test_build(init_options, &off, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, 0);
#ifndef PSTRHTTP_HAS_ZLIB
    PF_ASSERT_ALWAYS_NULL(test_build(init_options, NULL, NULL, &error));
    PF_ASSERT_ALWAYS_EQ(error, ENOTSUP);
#endif
    return PF_TEST_PASS;
}

const pf_test_t compress_tests[] = {
    { test_accept_list, "accept_list" },
    { test_options, "options" },
#ifdef PSTRHTTP_HAS_ZLIB
    { test_negotiation, "negotiation" },
    { test_which, "which" },
    { test_hooks, "hooks" },
    { test_head, "head" },
    { test_validators, "validators" },
    { test_files, "files" },
    { test_workers, "workers" },
#endif
    { 0 },
};
