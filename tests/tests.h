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

/** Log sink that counts messages and keeps the first one. */
struct test_log {
    int count;
    char first[512];
};
void test_log_fn(void *user, int level, const char *message);

#endif /* PSTRHTTP_TESTS_H */
