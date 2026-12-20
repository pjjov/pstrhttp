/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Response helpers for the core, middleware and backends. */

#ifndef PSTRHTTP_RESPONSE_H
#define PSTRHTTP_RESPONSE_H

#include "core/ctx.h"

/** Returns the reason phrase of a status, "Unknown" if there is none. */
const char *pstrhttp__reason(int status);

/** Whether responses with `status` have a body to announce: not 1xx, 204
    and 304. HEAD responses announce the body of GET without sending it. */
static inline bool pstrhttp__status_has_body(int status) {
    return status >= 200 && status != 204 && status != 304;
}

/** Returns false if the response must not have a body: HEAD requests,
    1xx, 204 and 304. */
static inline bool pstrhttp__response_has_body(const pstrhttp_ctx_t *ctx) {
    return ctx->method != PSTRHTTP_HEAD
        && pstrhttp__status_has_body(ctx->status);
}

/** Empties the response body: the buffer, a file descriptor, which is
    closed, and a stream, which stops being the body. */
void pstrhttp__body_reset(pstrhttp_ctx_t *ctx);

/** Reads the file body into `resBody`, for backends without
    `PSTRHTTP__CAP_FD`. Returns 0 or an errno code (the descriptor is
    closed either way). */
int pstrhttp__fd_to_body(pstrhttp_ctx_t *ctx);

/** Adds a response header without checking it. Returns 0 or ENOMEM. */
int pstrhttp__add_header(
    pstrhttp_ctx_t *ctx,
    const char *name,
    size_t nameLength,
    const char *value,
    size_t valueLength
);

#endif /* PSTRHTTP_RESPONSE_H */
