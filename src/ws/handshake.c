/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket handshakes, until the loop gets the socket. See ws.c.
*/

#include "backend/backend.h"
#include "core/ctx.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/response.h"
#include "proto/syntax.h"
#include "proto/wsframe.h"
#include "ws/private.h"
#include "ws/ws.h"

#include <cpolyfill/poller.h>
#include <errno.h>
#include <string.h>

/* True if the comma-separated header `name` has the token `token`. */
static bool has_token(
    pstrhttp_ctx_t *ctx, const char *name, const char *token
) {
    const pstring_t *h;

    for (size_t i = 0; (h = pstrhttp_header(ctx, name, i)); i++) {
        const char *p = pstrbuf(h), *end = p + pstrlen(h);
        pstring_t item;

        while (pstrhttp__next_item(&p, end, &item)) {
            if (pstrhttp__casecmp(&item, token, strlen(token)))
                return true;
        }
    }
    return false;
}

static pstrhttp_ws_t *ws_new(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    pstrhttp_ws_t *ws = pstrhttp__alloc(srv, sizeof(*ws));

    if (!ws)
        return NULL;
    memset(ws, 0, sizeof(*ws));
    ws->srv = srv;
    ws->loop = srv->wsloop;
    ws->route = ctx->route;
    ws->vt = ctx->route->node->ws;
    ws->sock = PF_SOCKET_INVALID;
    ws->state = WS_NEW;

    if (pf_mtx_init(&ws->lock, pf_mtx_plain) != pf_thrd_success) {
        pstrhttp__free(srv, ws, sizeof(*ws));
        return NULL;
    }
    if (pstrhttp__wsf_init(
            &ws->parser, ws->loop->maxMessage, srv->allocator, NULL, ws
        )) {
        pf_mtx_destroy(&ws->lock);
        pstrhttp__free(srv, ws, sizeof(*ws));
        return NULL;
    }
    return ws;
}

void pstrhttp__ws_free(pstrhttp_ws_t *ws) {
    pstrhttp_t *srv = ws->srv;
    struct out *o, *next;

    for (o = ws->head; o; o = next) {
        next = o->next;
        pstrhttp__ws_free_frame(srv, o);
    }
    pstrhttp__ws_free_frame(srv, ws->current);
    if (ws->extra)
        pstrhttp__free(srv, ws->extra, ws->extraLength);
    pstrhttp__wsf_free(&ws->parser);
    pf_mtx_destroy(&ws->lock);
    pstrhttp__free(srv, ws, sizeof(*ws));
}

int pstrhttp__ws_prepare(pstrhttp_ctx_t *ctx) {
    const pstring_t *key = pstrhttp_header(ctx, "Sec-WebSocket-Key", 0);
    const pstring_t *version;
    pstrhttp_ws_t *ws;

    if (ctx->method != PSTRHTTP_GET)
        return pstrhttp_throw(ctx, 400, "WebSocket handshakes use GET");

    /* A plain request to the endpoint: say what it takes. */
    if (!has_token(ctx, "Upgrade", "websocket")) {
        pstrhttp__add_header(ctx, "Upgrade", 7, "websocket", 9);
        pstrhttp__add_header(ctx, "Sec-WebSocket-Version", 21, "13", 2);
        return pstrhttp_throw(ctx, 426, "Expected a WebSocket handshake");
    }

    version = pstrhttp_header(ctx, "Sec-WebSocket-Version", 0);
    if (!version || pstrhttp_header(ctx, "Sec-WebSocket-Version", 1)
        || !pstrhttp__casecmp(version, "13", 2)) {
        pstrhttp__add_header(ctx, "Sec-WebSocket-Version", 21, "13", 2);
        return pstrhttp_throw(ctx, 426, "Unsupported WebSocket version");
    }

    if (!has_token(ctx, "Connection", "upgrade") || !key
        || pstrhttp_header(ctx, "Sec-WebSocket-Key", 1)
        || !pstrhttp__ws_key_valid(pstrbuf(key), pstrlen(key))
        || ctx->input != PSTRHTTP__INPUT_NONE)
        return pstrhttp_throw(ctx, 400, "Invalid WebSocket handshake");

    if (!(ctx->backend->caps & PSTRHTTP__CAP_WS) || !ctx->srv->wsloop) {
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "the %s backend can't upgrade to WebSockets",
            ctx->backend->name
        );
        return pstrhttp_throw(ctx, 501, NULL);
    }

    ws = ws_new(ctx);
    if (!ws)
        return -ENOMEM;
    pstrhttp__ws_accept(pstrbuf(key), pstrlen(key), ws->accept);

    pstrhttp__body_reset(ctx);
    pstrhttp_remove_header(ctx, "Content-Type");
    ctx->ws = ws;
    ctx->status = 101;
    return PSTRHTTP_END;
}

int pstrhttp__ws_headers(pstrhttp_ctx_t *ctx) {
    pstrhttp_ws_t *ws = ctx->ws;

    pstrhttp_remove_header(ctx, "Upgrade");
    pstrhttp_remove_header(ctx, "Connection");
    pstrhttp_remove_header(ctx, "Sec-WebSocket-Accept");
    if (pstrhttp__add_header(ctx, "Upgrade", 7, "websocket", 9)
        || pstrhttp__add_header(ctx, "Connection", 10, "Upgrade", 7)
        || pstrhttp__add_header(
            ctx,
            "Sec-WebSocket-Accept",
            20,
            ws->accept,
            PSTRHTTP__WS_ACCEPT_LENGTH
        ))
        return ENOMEM;
    return 0;
}

void pstrhttp__ws_discard(pstrhttp_ctx_t *ctx) {
    if (ctx->ws) {
        pstrhttp__ws_free(ctx->ws);
        ctx->ws = NULL;
    }
}

void pstrhttp__ws_attach(
    pstrhttp_ctx_t *ctx,
    pf_socket_t sock,
    const char *extra,
    size_t extraLength,
    void (*release)(void *),
    void *releaseData
) {
    pstrhttp_ws_t *ws = ctx->ws;
    struct pstrhttp__wsloop *l = ws->loop;

    ws->ctx = ctx;
    ws->sock = sock;
    ws->release = release;
    ws->releaseData = releaseData;
    if (extraLength) {
        ws->extra = pstrhttp__alloc(ctx->srv, extraLength);
        if (!ws->extra) {
            release(releaseData);
            pstrhttp__exchange_aborted(ctx);
            pstrhttp__exchange_done(ctx);
            return;
        }
        memcpy(ws->extra, extra, extraLength);
        ws->extraLength = extraLength;
    }

    pf_mtx_lock(&l->lock);
    listpush(incoming(l), ws);
    pf_mtx_unlock(&l->lock);
    pf_poller_wake(&l->poller);
}
