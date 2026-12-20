/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in middleware that the core calls itself. */

#ifndef PSTRHTTP_MIDDLEWARE_H
#define PSTRHTTP_MIDDLEWARE_H

#include <pstring/http.h>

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

/** Addresses tracked by the rate limits of `node`, for tests. */
size_t pstrhttp__rate_limit_count(const pstrhttp_node_t *node);

#endif /* PSTRHTTP_MIDDLEWARE_H */
