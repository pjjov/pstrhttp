/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  pstrhttp_open option checks and the initialization callback. */

#include "tests.h"

#include "backend/backend.h"
#include "core/server.h"
#include "core/tree.h"

#include <errno.h>
#include <pstring/http.h>

static int init_ok(pstrhttp_node_t *root, void *user) {
    (void)root;
    ++*(int *)user;
    return 0;
}

static int init_eperm(pstrhttp_node_t *root, void *user) {
    (void)root, (void)user;
    return EPERM;
}

static int init_negative(pstrhttp_node_t *root, void *user) {
    (void)root, (void)user;
    return -1;
}

/* AUTO, unless only FastCGI is built, which it never picks. */
static enum pstrhttp_backend any_backend(void) {
    return pstrhttp_has_backend(PSTRHTTP_BACKEND_HTTP1)
            || pstrhttp_has_backend(PSTRHTTP_BACKEND_MICROHTTPD)
        ? PSTRHTTP_BACKEND_AUTO
        : PSTRHTTP_BACKEND_FASTCGI;
}

static int test_null_options(int seed, int i) {
    (void)seed, (void)i;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(NULL));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    return PF_TEST_PASS;
}

static int test_missing_init(int seed, int i) {
    struct pstrhttp_opt opt = { 0 };
    (void)seed, (void)i;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    return PF_TEST_PASS;
}

static int test_has_backend(int seed, int i) {
    (void)seed, (void)i;
    PF_ASSERT_ALWAYS_EQ(pstrhttp_has_backend(PSTRHTTP_BACKEND_AUTO), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp_has_backend((enum pstrhttp_backend)99), 0);
#ifdef PSTRHTTP_HAS_HTTP1
    PF_ASSERT_ALWAYS(pstrhttp_has_backend(PSTRHTTP_BACKEND_HTTP1));
#else
    PF_ASSERT_ALWAYS(!pstrhttp_has_backend(PSTRHTTP_BACKEND_HTTP1));
#endif
#ifdef PSTRHTTP_HAS_FASTCGI
    PF_ASSERT_ALWAYS(pstrhttp_has_backend(PSTRHTTP_BACKEND_FASTCGI));
#else
    PF_ASSERT_ALWAYS(!pstrhttp_has_backend(PSTRHTTP_BACKEND_FASTCGI));
#endif
#ifdef PSTRHTTP_HAS_MICROHTTPD
    PF_ASSERT_ALWAYS(pstrhttp_has_backend(PSTRHTTP_BACKEND_MICROHTTPD));
#else
    PF_ASSERT_ALWAYS(!pstrhttp_has_backend(PSTRHTTP_BACKEND_MICROHTTPD));
#endif
    return PF_TEST_PASS;
}

static int test_missing_backend(int seed, int i) {
    static const enum pstrhttp_backend all[] = {
        PSTRHTTP_BACKEND_MICROHTTPD,
        PSTRHTTP_BACKEND_FASTCGI,
        PSTRHTTP_BACKEND_HTTP1,
    };
    int calls = 0;
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(all) / sizeof(all[0]); k++) {
        struct pstrhttp_opt opt = { .backend = all[k],
                                    .init = init_ok,
                                    .user = &calls };
        if (pstrhttp_has_backend(all[k]))
            continue;

        errno = 0;
        PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
        PF_ASSERT_ALWAYS_EQ(errno, ENOTSUP);
        PF_ASSERT_ALWAYS_EQ(calls, 0);
        return PF_TEST_PASS;
    }

    return pf_test_skip("every backend is built");
}

/* The first member of every backend options struct. */
struct any_backend_opt {
    enum pstrhttp_backend backend;
};

static int test_backend_options_mismatch(int seed, int i) {
    struct any_backend_opt bopt = { PSTRHTTP_BACKEND_FASTCGI };
    struct pstrhttp_opt opt = { .backend = PSTRHTTP_BACKEND_HTTP1,
                                .init = init_negative,
                                .backendOptions = &bopt };
    (void)seed, (void)i;

    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);

    bopt.backend = PSTRHTTP_BACKEND_AUTO;
    opt.backend = PSTRHTTP_BACKEND_AUTO;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    return PF_TEST_PASS;
}

/* AUTO: the built-in server, unless TLS is wanted. */
static int test_auto(int seed, int i) {
    struct pstrhttp_opt opt = { .address = "127.0.0.1", .init = init_ok };
    int calls = 0;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    if (any_backend() != PSTRHTTP_BACKEND_AUTO)
        return pf_test_skip("not built");

    opt.user = &calls;
    srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(
        (int)srv->backend->id,
        pstrhttp_has_backend(PSTRHTTP_BACKEND_HTTP1)
            ? (int)PSTRHTTP_BACKEND_HTTP1
            : (int)PSTRHTTP_BACKEND_MICROHTTPD
    );
    pstrhttp_close(srv);

    /* Refused before the tree is built, or by libmicrohttpd, which looks
       for the certificate. */
    calls = 0;
    opt.tls.certFile = "/nonexistent/cert.pem";
    opt.tls.keyFile = "/nonexistent/key.pem";
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS(errno == ENOTSUP || errno == ENOENT);
    PF_ASSERT_ALWAYS_EQ(
        calls, pstrhttp_has_backend(PSTRHTTP_BACKEND_MICROHTTPD)
    );
    return PF_TEST_PASS;
}

static int test_init_error(int seed, int i) {
    struct pstrhttp_opt opt = { .backend = any_backend(), .init = init_eperm };
    (void)seed, (void)i;

    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EPERM);

    opt.init = init_negative;
    errno = 0;
    PF_ASSERT_ALWAYS_NULL(pstrhttp_open(&opt));
    PF_ASSERT_ALWAYS_EQ(errno, EINVAL);
    return PF_TEST_PASS;
}

static int test_init_called_once(int seed, int i) {
    int calls = 0;
    struct pstrhttp_opt opt = { .backend = any_backend(),
                                .init = init_ok,
                                .user = &calls };
    pstrhttp_t *srv;
    (void)seed, (void)i;

    /* Port 0 on loopback, so the test never clashes with a server. */
    opt.address = "127.0.0.1";
    srv = pstrhttp_open(&opt);
    PF_ASSERT_ALWAYS_EQ(calls, 1);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    PF_ASSERT_ALWAYS_NOT_NULL(pstrhttp_root(srv));
    pstrhttp_close(srv);
    return PF_TEST_PASS;
}

const pf_test_t lifecycle_tests[] = {
    { test_null_options, "null_options" },
    { test_missing_init, "missing_init" },
    { test_has_backend, "has_backend" },
    { test_missing_backend, "missing_backend" },
    { test_backend_options_mismatch, "backend_options_mismatch" },
    { test_auto, "auto" },
    { test_init_error, "init_error" },
    { test_init_called_once, "init_called_once" },
    { 0 },
};
