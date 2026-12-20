/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Context accessors, per-request values, request IDs and logging.
*/

#include "core/ctx.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"
#include "proto/syntax.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Accessors and values                                                     */
/* ------------------------------------------------------------------------ */

PSTR_API pstrhttp_t *pstrhttp_server(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->srv : NULL;
}

PSTR_API const pstrhttp_node_t *pstrhttp_route_of(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->route->node : NULL;
}

PSTR_API const char *pstrhttp_route_name(pstrhttp_ctx_t *ctx) {
    const pstrhttp_node_t *node = pstrhttp_route_of(ctx);

    /* Names are NUL-terminated copies, see pstrhttp__strdup. */
    return node && pstrlen(&node->name) ? pstrbuf(&node->name) : NULL;
}

PSTR_API allocator_t *pstrhttp_arena(pstrhttp_ctx_t *ctx) {
    return ctx ? pstrhttp__ctx_arena(ctx) : NULL;
}

PSTR_API int pstrhttp_aborted(pstrhttp_ctx_t *ctx) {
    return ctx && PF_ATOMIC_LOAD(&ctx->aborted);
}

PSTR_API void *pstrhttp_get(pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key) {
    if (!ctx || !key)
        return NULL;

    if (ctx->values) {
        VECFOREACH(ctx->values, it) {
            if (it->key == key)
                return it->value;
        }
    }

    return pstrhttp__route_value(ctx->route, key);
}

PSTR_API int pstrhttp_ctx_set(
    pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key, void *value
) {
    pstrhttp__value entry = { key, value, NULL };

    if (!ctx || !key)
        return EINVAL;

    if (!ctx->values) {
        ctx->values = vecnew(pstrhttp__value, pstrhttp__ctx_arena(ctx));
        if (!ctx->values)
            return ENOMEM;
    }

    VECFOREACH(ctx->values, it) {
        if (it->key == key) {
            it->value = value;
            return 0;
        }
    }

    return vecpush(ctx->values, &entry, 1) ? ENOMEM : 0;
}

PSTR_API int pstrhttp_defer(
    pstrhttp_ctx_t *ctx, pstrhttp_free_fn *fn, void *value
) {
    struct pstrhttp__deferred *d;

    if (!fn)
        return EINVAL;

    /* Ownership passes to the server even when the call fails. */
    d = ctx ? allocate(pstrhttp__ctx_arena(ctx), sizeof(*d)) : NULL;
    if (!d) {
        fn(value);
        return ctx ? ENOMEM : EINVAL;
    }

    d->fn = fn;
    d->value = value;
    d->next = ctx->deferred;
    ctx->deferred = d;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Request IDs and logging                                                  */
/* ------------------------------------------------------------------------ */

#define REQUEST_ID_MAX 64

/* Accepts IDs of up to 64 characters from `[A-Za-z0-9._:-]`, which can't
   inject anything into logs or headers. */
static bool valid_request_id(const pstring_t *id) {
    const char *buf = pstrbuf(id);
    size_t length = pstrlen(id);

    if (length == 0 || length > REQUEST_ID_MAX)
        return false;

    for (size_t i = 0; i < length; i++) {
        if (!pstrhttp__is_alnum_or(buf[i], "._:-"))
            return false;
    }
    return true;
}

/* splitmix64: spreads consecutive counters over the whole range. */
static uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

PSTR_API const pstring_t *pstrhttp_request_id(pstrhttp_ctx_t *ctx) {
    static const char hex[] = "0123456789abcdef";
    const pstring_t *header;
    char id[16];
    uint64_t n;

    if (!ctx)
        return NULL;
    if (pstrlen(&ctx->requestId))
        return &ctx->requestId;

    header = pstrhttp_header(ctx, "X-Request-Id", 0);
    if (header && valid_request_id(header)) {
        ctx->requestId = *header;
        return &ctx->requestId;
    }

    n = mix(ctx->srv->idBase + PF_ATOMIC_FETCH_ADD(&ctx->srv->idCounter, 1));
    for (int i = 15; i >= 0; i--, n >>= 4)
        id[i] = hex[n & 15];

    if (pstrhttp__ctx_strdup(ctx, &ctx->requestId, id, sizeof(id)))
        return NULL;
    return &ctx->requestId;
}

PSTR_API void pstrhttp_log(
    pstrhttp_ctx_t *ctx, int level, const char *format, ...
) {
    const pstring_t *id;
    char message[512];
    va_list ap;

    if (!ctx || !format || !ctx->srv->opt.log)
        return;

    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);

    id = pstrhttp_request_id(ctx);
    pstrhttp__log(
        ctx->srv,
        level,
        "[%.*s] %s",
        id ? (int)pstrlen(id) : 1,
        id ? pstrbuf(id) : "-",
        message
    );
}
