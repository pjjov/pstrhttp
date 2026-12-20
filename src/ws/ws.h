/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket handshakes and connections, as the core and the backends
    see them. */

#ifndef PSTRHTTP_WS_H
#define PSTRHTTP_WS_H

#include <pstring/http.h>

/** HANDLER stage of WebSocket nodes: checks the handshake and prepares
    `ctx->ws` with status 101. Returns `PSTRHTTP_END`, `PSTRHTTP_ERROR`
    (400, 426, 501) or a negative errno code. */
int pstrhttp__ws_prepare(pstrhttp_ctx_t *ctx);

/** Adds the 101 headers. Returns 0 or ENOMEM. */
int pstrhttp__ws_headers(pstrhttp_ctx_t *ctx);

/** Frees `ctx->ws` when the upgrade doesn't happen. */
void pstrhttp__ws_discard(pstrhttp_ctx_t *ctx);

/** Starts and stops the thread of WebSocket connections. Stopping
    closes the connections left (1001). */
int pstrhttp__wsloop_start(pstrhttp_t *srv);
void pstrhttp__wsloop_stop(pstrhttp_t *srv);

/** Shutdown: sends 1001 to every connection and refuses new ones;
    `abort` closes them all now. Any thread, not async-signal-safe. */
void pstrhttp__ws_going_away(pstrhttp_t *srv);
void pstrhttp__ws_abort(pstrhttp_t *srv);

#endif /* PSTRHTTP_WS_H */
