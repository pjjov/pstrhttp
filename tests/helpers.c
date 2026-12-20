/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#include "tests.h"

#include "core/server.h"

#include <stdio.h>
#include <string.h>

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

int test_request(
    pstrhttp_t *srv,
    const char *method,
    const char *url,
    const char *body,
    struct pstrhttp_response *out
) {
    struct pstrhttp_request req = {
        .method = method,
        .url = url,
        .body = body,
        .bodyLength = body ? strlen(body) : 0,
    };

    return pstrhttp_dispatch(srv, &req, out);
}

int test_body_is(const struct pstrhttp_response *res, const char *text) {
    size_t length = strlen(text);

    return pstrlen(&res->body) == length
        && (length == 0 || memcmp(pstrbuf(&res->body), text, length) == 0);
}

const char *test_header(const struct pstrhttp_response *res, const char *name) {
    static char buffer[512];
    size_t length = 0;
    const char *value = pstrhttp_response_header(res, name, &length);

    if (!value || length >= sizeof(buffer))
        return NULL;

    memcpy(buffer, value, length);
    buffer[length] = '\0';
    return buffer;
}
