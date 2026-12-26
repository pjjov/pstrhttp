/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#ifndef PSTRHTTP_TESTS_H
#define PSTRHTTP_TESTS_H

#include <cpolyfill/assert.h>
#include <cpolyfill/test.h>

/* One array of tests per source file, listed in main.c. */
extern const pf_test_t lifecycle_tests[];
extern const pf_test_t path_tests[];
extern const pf_test_t tree_tests[];
extern const pf_test_t router_tests[];
extern const pf_test_t pipeline_tests[];
extern const pf_test_t request_tests[];
extern const pf_test_t response_tests[];
extern const pf_test_t json_tests[];
extern const pf_test_t view_tests[];
extern const pf_test_t template_tests[];
extern const pf_test_t microhttpd_tests[];
extern const pf_test_t worker_tests[];
extern const pf_test_t multipart_tests[];
extern const pf_test_t file_tests[];
extern const pf_test_t static_tests[];
extern const pf_test_t stream_tests[];
extern const pf_test_t syntax_tests[];
extern const pf_test_t security_tests[];
extern const pf_test_t compress_tests[];
extern const pf_test_t wsframe_tests[];
extern const pf_test_t ws_tests[];
extern const pf_test_t h1_tests[];
extern const pf_test_t http1_tests[];
extern const pf_test_t http1_only_tests[];
extern const pf_test_t fcgi_tests[];
extern const pf_test_t fastcgi_tests[];
extern const pf_test_t fastcgi_only_tests[];

/* Helpers (helpers.c) */

struct pstrhttp_t;
struct pstrhttp_node_t;

struct test_log;

/** Builds a server without a backend, logging to `log` (may be NULL).
    Returns NULL and sets `*error` on failure. */
struct pstrhttp_t *test_build(
    int (*init)(struct pstrhttp_node_t *, void *),
    void *user,
    struct test_log *log,
    int *error
);

/** Frees a server from `test_build`. */
void test_free(struct pstrhttp_t *srv);

struct pstrhttp_response;

/** Dispatches `method url` with an optional body and no headers. */
int test_request(
    struct pstrhttp_t *srv,
    const char *method,
    const char *url,
    const char *body,
    struct pstrhttp_response *out
);

/** Returns non-zero if the captured body is exactly `text`. */
int test_body_is(const struct pstrhttp_response *res, const char *text);

/** Returns the first value of a response header, NUL-terminated in a
    static buffer, or NULL. */
const char *test_header(const struct pstrhttp_response *res, const char *name);

/** Creates a unique directory under $TMPDIR (or the working directory)
    and writes its path to `out`. Returns 0 or -1. */
int test_tempdir(char *out, size_t size);

/** Log sink that counts messages and keeps the first one. */
struct test_log {
    int count;
    char first[512];
};
void test_log_fn(void *user, int level, const char *message);

#endif /* PSTRHTTP_TESTS_H */
