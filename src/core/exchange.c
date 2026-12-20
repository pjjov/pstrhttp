/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The start, body and end of an exchange, as the backends see it, and
    the contexts held past the end.
*/

#include "backend/backend.h"
#include "core/ctx.h"
#include "core/path.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/request.h"
#include "http/stream.h"
#include "middleware/middleware.h"
#include "proto/multipart.h"
#include "proto/syntax.h"
#include "ws/ws.h"

#include <errno.h>
#include <pstring/transform.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Start                                                                    */
/* ------------------------------------------------------------------------ */

static int copy_headers(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__request *req
) {
    allocator_t *arena = pstrhttp__ctx_arena(ctx);

    ctx->headers = vecnew(pstrhttp__header, arena);
    ctx->resHeaders = vecnew(pstrhttp__header, arena);
    if (!ctx->headers || !ctx->resHeaders
        || vecreserve(ctx->headers, req->headerCount))
        return ENOMEM;

    for (size_t i = 0; i < req->headerCount; i++) {
        const pstring_t *n = &req->headerNames[i], *v = &req->headerValues[i];
        pstrhttp__header h;

        if (pstrhttp__ctx_strdup(ctx, &h.name, pstrbuf(n), pstrlen(n))
            || pstrhttp__ctx_strdup(ctx, &h.value, pstrbuf(v), pstrlen(v))
            || vecpush(ctx->headers, &h, 1))
            return ENOMEM;
    }

    return 0;
}

static int route(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    size_t length = pstrlen(&ctx->target), outLength = 0;
    struct pstrhttp__match m;
    char *path;

    path = allocate(pstrhttp__ctx_arena(ctx), length + 1);
    if (!path)
        return ENOMEM;

    if (pstrhttp__path_normalize(
            path, &outLength, pstrbuf(&ctx->target), length
        )) {
        ctx->invalid = "Invalid request target";
        return 0;
    }
    ctx->path = pstrhttp__slice(path, outLength);

    if (srv->maxParams) {
        ctx->params = allocate(
            pstrhttp__ctx_arena(ctx), srv->maxParams * sizeof(*ctx->params)
        );
        if (!ctx->params)
            return ENOMEM;
    }

    if (pstrhttp__router_match(srv, ctx->method, &ctx->path, ctx->params, &m)
        == 0) {
        ctx->route = m.route;
        ctx->paramCount = m.paramCount;
    } else {
        ctx->allowed = m.allowed;
    }
    return 0;
}

static void detect_body(pstrhttp_ctx_t *ctx) {
    bool chunked = false;

    VECFOREACH(ctx->headers, h) {
        uint64_t length;

        if (pstrhttp__casecmp(&h->name, "Content-Length", 14)) {
            if (!pstrhttp__number(
                    pstrbuf(&h->value), pstrlen(&h->value), &length
                )
                || (ctx->hasLength && length != ctx->contentLength)) {
                ctx->invalid = "Invalid Content-Length";
                break;
            }
            ctx->hasLength = true;
            ctx->contentLength = length;
        } else if (pstrhttp__casecmp(&h->name, "Transfer-Encoding", 17)) {
            chunked = true;
        }
    }

    if (chunked && ctx->hasLength && !ctx->invalid)
        ctx->invalid = "Both Content-Length and Transfer-Encoding";

    if (chunked || (ctx->hasLength && ctx->contentLength > 0))
        ctx->input = ctx->invalid ? PSTRHTTP__INPUT_DISCARD
                                  : PSTRHTTP__INPUT_WAITING;
}

static int begin(pstrhttp_ctx_t *ctx, const struct pstrhttp__request *req) {
    allocator_t *arena = pstrhttp__ctx_arena(ctx);
    const pstring_t *m = &req->method, *t = &req->target, *a = &req->remoteAddr;

    if (pstrhttp__ctx_strdup(ctx, &ctx->methodName, pstrbuf(m), pstrlen(m))
        || pstrhttp__ctx_strdup(ctx, &ctx->target, pstrbuf(t), pstrlen(t))
        || pstrhttp__ctx_strdup(ctx, &ctx->remoteAddr, pstrbuf(a), pstrlen(a))
        || copy_headers(ctx, req))
        return ENOMEM;

    if (pstralloc(&ctx->resBody, 64, arena) || pstralloc(&ctx->body, 16, arena))
        return ENOMEM;

    ctx->method = pstrhttp__method_bit(&ctx->methodName);
    ctx->secure = req->secure;
    if (ctx->srv->opt.flags & PSTRHTTP_OPT_TRUST_PROXY)
        pstrhttp__proxy_apply(ctx);

    if (route(ctx))
        return ENOMEM;
    if (!ctx->route->node && ctx->method == PSTRHTTP_OPTIONS)
        pstrhttp__cors_find(ctx);

    detect_body(ctx);
    return 0;
}

pstrhttp_ctx_t *pstrhttp__exchange_begin(
    pstrhttp_t *srv,
    const struct pstrhttp__backend *backend,
    void *conn,
    const struct pstrhttp__request *req
) {
    pstrhttp_ctx_t *ctx = pstrhttp__ctx_get(srv);

    if (!ctx) {
        errno = ENOMEM;
        return NULL;
    }

    ctx->srv = srv;
    ctx->backend = backend;
    ctx->conn = conn;
    ctx->route = &srv->unmatched;
    ctx->status = 200;
    ctx->stage = PSTRHTTP__STAGE_BEFORE;
    ctx->depthLimit = SIZE_MAX;

    if (begin(ctx, req)) {
        pstrhttp__ctx_put(ctx);
        errno = ENOMEM;
        return NULL;
    }

    return ctx;
}

/* ------------------------------------------------------------------------ */
/* Request body and end                                                     */
/* ------------------------------------------------------------------------ */

static int body_failed(pstrhttp_ctx_t *ctx, int error) {
    ctx->bodyError = error;
    ctx->input = PSTRHTTP__INPUT_DISCARD;
    return error;
}

int pstrhttp__exchange_body(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
) {
    const pstrhttp_node_t *node = ctx->route->node;
    int rc = 0;

    if (ctx->input != PSTRHTTP__INPUT_READING)
        return EINVAL;

    if (length == 0) {
        ctx->input = PSTRHTTP__INPUT_DONE;
        if (node->bodyMode == PSTRHTTP__BODY_STREAM)
            rc = ((pstrhttp_data_fn *)node->bodyFn)(ctx, NULL, 0);
        else if (node->bodyMode == PSTRHTTP__BODY_MULTIPART) {
            rc = pstrhttp__mp_finish(ctx->mp);
            if (!rc)
                rc = ((pstrhttp_part_fn *)node->bodyFn)(ctx, NULL, NULL, 0);
        }
        return rc ? body_failed(ctx, rc > 0 ? rc : EINVAL) : 0;
    }

    if (length > ctx->bodyLimit - ctx->received)
        return body_failed(ctx, EMSGSIZE);
    ctx->received += length;

    if (node->bodyMode == PSTRHTTP__BODY_STREAM)
        rc = ((pstrhttp_data_fn *)node->bodyFn)(ctx, data, length);
    else if (node->bodyMode == PSTRHTTP__BODY_MULTIPART)
        rc = pstrhttp__mp_feed(ctx->mp, data, length);
    else if (pstrcatb(&ctx->body, data, length))
        rc = ENOMEM;

    return rc ? body_failed(ctx, rc > 0 ? rc : EINVAL) : 0;
}

void pstrhttp__exchange_aborted(pstrhttp_ctx_t *ctx) {
    PF_ATOMIC_STORE(&ctx->aborted, 1);
}

void pstrhttp__exchange_done(pstrhttp_ctx_t *ctx) {
    ctx->stage = PSTRHTTP__STAGE_DONE;
    pstrhttp__ws_discard(ctx);
    if (ctx->stream)
        pstrhttp__stream_done(ctx->stream); /* Puts it with the last ref */
    else
        pstrhttp__ctx_put(ctx);
}

/* ------------------------------------------------------------------------ */
/* Held contexts                                                            */
/* ------------------------------------------------------------------------ */

void pstrhttp__orphan_add(pstrhttp_t *srv) {
    pf_mtx_lock(&srv->orphanLock);
    srv->orphans++;
    pf_mtx_unlock(&srv->orphanLock);
}

void pstrhttp__orphan_remove(pstrhttp_t *srv) {
    pf_mtx_lock(&srv->orphanLock);
    if (--srv->orphans == 0)
        pf_cnd_broadcast(&srv->orphanCond);
    pf_mtx_unlock(&srv->orphanLock);
}

void pstrhttp__orphan_done(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;

    if (ctx->stream)
        pstrhttp__stream_done(ctx->stream);
    else
        pstrhttp__ctx_put(ctx);
    pstrhttp__orphan_remove(srv);
}

void pstrhttp__orphans_wait(pstrhttp_t *srv) {
    pf_mtx_lock(&srv->orphanLock);
    while (srv->orphans)
        pf_cnd_wait(&srv->orphanCond, &srv->orphanLock);
    pf_mtx_unlock(&srv->orphanLock);
}
