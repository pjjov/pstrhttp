/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  JSON bodies, responses and error rendering. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/http/json.h>
#include <stdio.h>
#include <string.h>

struct user {
    pstring_t name;
    int age;
};

static int user_fields(pserde_t *s, void *value) {
    struct user *u = value;
    return pserde_pstring(s, "name", &u->name)
        || pserde_int_range(s, "age", 0, 200, &u->age);
}

static int create_user(pstrhttp_ctx_t *ctx) {
    struct user u = { 0 };
    int rc = pstrhttp_json_body(ctx, user_fields, &u);

    if (rc != PSTRHTTP_NEXT)
        return rc;

    u.age++;
    /* Nothing to release: the leak checker would tell. */
    return pstrhttp_json_send(ctx, 201, user_fields, &u);
}

static int fail(pstrhttp_ctx_t *ctx) {
    return pstrhttp_throw(ctx, 404, "No \"user\"\n");
}

static int fail_errno(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return -EIO;
}

/* Responses that already have another body when the JSON replaces it. */
static char body_file[512];

static int file_then_fail(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_send_file(ctx, body_file, 0);
    return rc < 0 ? rc : pstrhttp_throw(ctx, 403, "denied");
}

static int stream_then_fail(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s = pstrhttp_stream(ctx);

    if (!s)
        return -errno;
    pstrhttp_stream_write(s, "secret", 6);
    pstrhttp_stream_end(s);
    return pstrhttp_throw(ctx, 403, "denied");
}

static int file_then_send(pstrhttp_ctx_t *ctx) {
    struct user u = { .age = 7 };
    int rc = pstrhttp_send_file(ctx, body_file, 0);
    return rc < 0 ? rc : pstrhttp_json_send(ctx, 200, user_fields, &u);
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, pstrhttp_json_errors);
    pstrhttp_route(root, PSTRHTTP_POST, "/users", create_user);
    pstrhttp_route(root, PSTRHTTP_GET, "/fail", fail);
    pstrhttp_route(root, PSTRHTTP_GET, "/errno", fail_errno);
    pstrhttp_route(root, PSTRHTTP_GET, "/file-fail", file_then_fail);
    pstrhttp_route(root, PSTRHTTP_GET, "/stream-fail", stream_then_fail);
    pstrhttp_route(root, PSTRHTTP_GET, "/file-json", file_then_send);
    return 0;
}

static int post_json(
    pstrhttp_t *srv,
    const char *type,
    const char *body,
    struct pstrhttp_response *res
) {
    struct pstrhttp_header h = { "Content-Type", type };
    struct pstrhttp_request req = {
        .method = "POST",
        .url = "/users",
        .headers = &h,
        .headerCount = type ? 1 : 0,
        .body = body,
        .bodyLength = strlen(body),
    };
    return pstrhttp_dispatch(srv, &req, res);
}

static int test_body_and_send(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(
        post_json(
            srv,
            "application/json; charset=utf-8",
            "{\"name\": \"Ana\", \"age\": 30}",
            &res
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, "{\"name\":\"Ana\",\"age\":31}"));
    PF_ASSERT_ALWAYS(
        strcmp(test_header(&res, "Content-Type"), "application/json") == 0
    );
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        post_json(
            srv,
            "Application/Vnd.Api+JSON",
            "{\"name\": \"a name long enough to be allocated\", \"age\": 1}",
            &res
        ),
        0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_body_errors(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(post_json(srv, "text/plain", "{}", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 415);
    PF_ASSERT_ALWAYS(test_body_is(
        &res, "{\"status\":415,\"message\":\"Expected application/json\"}"
    ));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post_json(srv, NULL, "{}", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 415);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        post_json(srv, "application/json", "{\"age\": \"x\"}", &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    /* The message names the field with a JSON Pointer. */
    PF_ASSERT_ALWAYS(strstr(pstrbuf(&res.body), "/age") != NULL);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        post_json(srv, "application/json", "{\"age\": 300}", &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(post_json(srv, "application/json", "{", &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        post_json(srv, "application/json", "{\"unknown\": 1}", &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 400);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_errors_hook(int seed, int i) {
    struct pstrhttp_response res;
    int error = 0;
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/fail", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    PF_ASSERT_ALWAYS(test_body_is(
        &res, "{\"status\":404,\"message\":\"No \\\"user\\\"\\n\"}"
    ));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/errno", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 500);
    PF_ASSERT_ALWAYS(test_body_is(
        &res, "{\"status\":500,\"message\":\"Internal Server Error\"}"
    ));
    pstrhttp_response_free(&res);

    /* Unmatched requests go through the root's ERROR hooks too. */
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/nope", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    PF_ASSERT_ALWAYS(
        test_body_is(&res, "{\"status\":404,\"message\":\"Not Found\"}")
    );
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

/* JSON replaces a file or stream body set earlier, which must not leak
   into the response. */
static int test_replaces_body(int seed, int i) {
    static const char denied[] = "{\"status\":403,\"message\":\"denied\"}";
    struct pstrhttp_response res;
    int error = 0;
    char dir[256];
    pstrhttp_t *srv = test_build(init, NULL, NULL, &error);
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(error, 0);
    PF_ASSERT_ALWAYS_EQ(test_tempdir(dir, sizeof(dir)), 0);
    snprintf(body_file, sizeof(body_file), "%s/secret.txt", dir);
    PF_ASSERT_ALWAYS_EQ(pf_write_file(body_file, "secret", 6, 0), 0);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/file-fail", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 403);
    PF_ASSERT_ALWAYS(test_body_is(&res, denied));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(
        test_request(srv, "GET", "/stream-fail", NULL, &res), 0
    );
    PF_ASSERT_ALWAYS_EQ(res.status, 403);
    PF_ASSERT_ALWAYS(test_body_is(&res, denied));
    pstrhttp_response_free(&res);

    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/file-json", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "{\"name\":\"\",\"age\":7}"));
    pstrhttp_response_free(&res);

    pf_unlink(body_file);
    pf_rmdir(dir);
    test_free(srv);
    return PF_TEST_PASS;
}

const pf_test_t json_tests[] = {
    { test_body_and_send, "body_and_send" },
    { test_body_errors, "body_errors" },
    { test_errors_hook, "errors_hook" },
    { test_replaces_body, "replaces_body" },
    { 0 },
};
