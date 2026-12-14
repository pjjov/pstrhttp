/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#include "tests.h"

#include "internal.h"

#include <stdio.h>

pstrhttp_t *test_build(
    pstrhttp_init_fn *init, void *user, struct test_log *log, int *error
) {
    struct pstrhttp_opt opt = { .init = init, .user = user };

    if (log) {
        opt.log = test_log_fn;
        opt.logUser = log;
    }
    pstrhttp_t *srv = NULL;

    *error = pstrhttp__build(&opt, &srv);
    return srv;
}

void test_free(pstrhttp_t *srv) {
    if (srv)
        pstrhttp__destroy(srv);
}

void test_log_fn(void *user, int level, const char *message) {
    struct test_log *log = user;
    (void)level;

    if (log->count++ == 0)
        snprintf(log->first, sizeof(log->first), "%s", message);
}
