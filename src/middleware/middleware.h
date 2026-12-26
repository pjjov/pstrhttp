/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in middleware that the core calls itself. */

#ifndef PSTRHTTP_MIDDLEWARE_H
#define PSTRHTTP_MIDDLEWARE_H

#include <pstring/http.h>

#include <stdbool.h>
#include <stddef.h>

/** With `PSTRHTTP_OPT_TRUST_PROXY`: takes the client address and scheme
    from `Forwarded` or `X-Forwarded-For`/`-Proto`. */
void pstrhttp__proxy_apply(pstrhttp_ctx_t *ctx);

/** For an unmatched OPTIONS request that is a CORS preflight: sets
    `ctx->preflight` to the CORS settings of the route it asks about. */
void pstrhttp__cors_find(pstrhttp_ctx_t *ctx);

/** Answers the preflight found by `pstrhttp__cors_find` (HANDLER stage
    of unmatched requests). Returns `PSTRHTTP_END` or a negative errno. */
int pstrhttp__cors_preflight(pstrhttp_ctx_t *ctx);

/** Whether `pstrhttp__compress` still has to run for this response. */
bool pstrhttp__compress_wanted(const pstrhttp_ctx_t *ctx);

/** Last step after the AFTER hooks, called like one of them: compresses the
    body if `pstrhttp_use_compression`, the response and the client allow it.
    Never fails. */
int pstrhttp__compress(pstrhttp_ctx_t *ctx);

/** Clients tracked by the rate limits of `node`, for tests. */
size_t pstrhttp__rate_limit_count(const pstrhttp_node_t *node);

#endif /* PSTRHTTP_MIDDLEWARE_H */
