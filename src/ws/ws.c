/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket connections.

    Handshake: a request routed to a WebSocket node runs its BEFORE hooks,
    then `pstrhttp__ws_prepare` (the HANDLER stage) checks the handshake
    and answers 101; AFTER hooks run as usual. At SEND, a 101 goes to the
    backend's `upgrade`, which writes it and hands the socket over with
    `pstrhttp__ws_attach`. Any other status (an AFTER hook or an error
    replaced the 101) is sent normally and the connection is dropped.

    Connections then live on one thread of the server (the "loop"), which
    polls their sockets with `pf_poller`. Every callback of a connection
    runs there, so calls never overlap. `open` gets the upgrade request,
    and the exchange ends right after it.

    Sending, from any thread: `pstrhttp_ws_send` and `pstrhttp_ws_close`
    encode a frame, queue it under the connection's lock and schedule the
    connection: it goes on the loop's pending list (`scheduled` is set
    and cleared under the loop's lock) and the poller is woken. The loop
    writes until the socket would block, then waits for POLLOUT. Pongs
    and keep-alive pings go out between queued frames.

    Closing: a close frame is the last thing written. Whoever closes
    first, the server closes the socket once both close frames went
    through, after `CLOSE_TIMEOUT_MS` without the peer's, or at once after
    a protocol error (the close frame says why: 1002, 1007, 1009). The
    `close` callback runs once, with the peer's code, ours when the peer
    didn't answer, or 1006 when the connection just broke.

    Lifetime: only the loop frees a connection, after the batch of events
    that finished it, so later events of the batch can't touch freed
    memory. Users may call `pstrhttp_ws_send` until `close` returns.

    Shutdown: the backend calls `pstrhttp__ws_going_away` (1001 to every
    connection) and later `pstrhttp__ws_abort` (close the rest now);
    `pstrhttp__destroy` stops the loop, which aborts what is left.

    Files: this one has the send queue and the public API,
    handshake.c everything up to the hand-over, loop.c the thread.
*/

#include "ws/ws.h"
#include "core/router.h"
#include "core/server.h"
#include "proto/wsframe.h"
#include "ws/private.h"

#include <errno.h>
#include <string.h>

/** Queued frames and bytes before `pstrhttp_ws_send` gets EAGAIN. A send
    to an empty queue is always taken. */
#define QUEUE_FRAMES 256
#define QUEUE_BYTES ((size_t)1 << 20)

/* ------------------------------------------------------------------------ */
/* Frames and the queue                                                     */
/* ------------------------------------------------------------------------ */

struct out *pstrhttp__ws_make_frame(
    pstrhttp_t *srv,
    int opcode,
    const char *a,
    size_t aLength,
    const char *b,
    size_t bLength
) {
    unsigned char header[PSTRHTTP__WS_HEADER_MAX];
    size_t n = pstrhttp__wsf_header(header, opcode, aLength + bLength);
    struct out *o = pstrhttp__alloc(srv, sizeof(*o) + n + aLength + bLength);

    if (!o)
        return NULL;
    o->next = NULL;
    o->length = n + aLength + bLength;
    o->close = opcode == PSTRHTTP__WS_CLOSE;
    memcpy(o->data, header, n);
    if (aLength)
        memcpy(o->data + n, a, aLength);
    if (bLength)
        memcpy(o->data + n + aLength, b, bLength);
    return o;
}

void pstrhttp__ws_free_frame(pstrhttp_t *srv, struct out *o) {
    if (o)
        pstrhttp__free(srv, o, sizeof(*o) + o->length);
}

/* Puts the connection on the loop's pending list. With `ws->lock`. */
static void schedule(pstrhttp_ws_t *ws) {
    struct pstrhttp__wsloop *l = ws->loop;
    bool wake = false;

    pf_mtx_lock(&l->lock);
    if (!ws->scheduled) {
        ws->scheduled = true;
        listpush(pending(l), ws);
        l->pendingCount++;
        wake = true;
    }
    pf_mtx_unlock(&l->lock);
    if (wake)
        pf_poller_wake(&l->poller);
}

/* Appends a frame. With `ws->lock`. */
static void enqueue(pstrhttp_ws_t *ws, struct out *o) {
    if (ws->tail)
        ws->tail->next = o;
    else
        ws->head = o;
    ws->tail = o;
    ws->queuedBytes += o->length;
    ws->queuedFrames++;
    schedule(ws);
}

void pstrhttp__ws_queue_close(
    pstrhttp_ws_t *ws, int code, const char *reason, size_t length
) {
    pstrhttp_t *srv = ws->srv; /* `ws` isn't touched after the unlock */
    unsigned char payload[2];
    struct out *o;

    if (length > PSTRHTTP__WS_REASON_MAX)
        length = PSTRHTTP__WS_REASON_MAX;
    payload[0] = (unsigned char)(code >> 8);
    payload[1] = (unsigned char)code;
    o = pstrhttp__ws_make_frame(
        srv,
        PSTRHTTP__WS_CLOSE,
        (const char *)payload,
        code ? 2 : 0,
        reason,
        code && reason ? length : 0
    );

    pf_mtx_lock(&ws->lock);
    if (ws->state != WS_OPEN && ws->state != WS_NEW) {
        pf_mtx_unlock(&ws->lock);
        pstrhttp__ws_free_frame(srv, o);
        return;
    }
    ws->state = WS_CLOSING;
    ws->localCode = code ? code : PSTRHTTP__WS_NO_STATUS;
    ws->localReasonLength = code && reason ? length : 0;
    if (ws->localReasonLength)
        memcpy(ws->localReason, reason, ws->localReasonLength);
    if (o) {
        enqueue(ws, o);
    } else {
        /* No memory for the frame: close without one. */
        schedule(ws);
    }
    pf_mtx_unlock(&ws->lock);
}

/* ------------------------------------------------------------------------ */
/* Public API                                                               */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_ws_send(
    pstrhttp_ws_t *ws,
    enum pstrhttp_ws_type type,
    const char *data,
    size_t length
) {
    pstrhttp_t *srv;
    struct out *o;
    int rc = 0;

    if (!ws || (type != PSTRHTTP_WS_TEXT && type != PSTRHTTP_WS_BINARY)
        || (!data && length))
        return EINVAL;
    if (length > ws->loop->maxMessage)
        return EMSGSIZE;
    /* The peer would fail the connection. */
    if (type == PSTRHTTP_WS_TEXT && !pstrhttp__utf8_valid(data, length))
        return EINVAL;

    srv = ws->srv; /* `ws` isn't touched after the unlock */
    o = pstrhttp__ws_make_frame(
        srv,
        type == PSTRHTTP_WS_TEXT ? PSTRHTTP__WS_TEXT : PSTRHTTP__WS_BINARY,
        data,
        length,
        NULL,
        0
    );
    if (!o)
        return ENOMEM;

    pf_mtx_lock(&ws->lock);
    if (ws->state != WS_OPEN)
        rc = EPIPE;
    else if (
        ws->head
        && (ws->queuedFrames >= QUEUE_FRAMES
            || ws->queuedBytes + o->length > QUEUE_BYTES)
    )
        rc = EAGAIN;
    else
        enqueue(ws, o);
    pf_mtx_unlock(&ws->lock);

    if (rc)
        pstrhttp__ws_free_frame(srv, o);
    return rc;
}

PSTR_API void pstrhttp_ws_close(
    pstrhttp_ws_t *ws, int code, const char *reason
) {
    size_t length;

    if (!ws)
        return;
    if (!pstrhttp__ws_code_valid(code))
        code = PSTRHTTP__WS_NORMAL;

    /* Cut at a character boundary, and drop an invalid reason. */
    length = reason ? strlen(reason) : 0;
    if (length > PSTRHTTP__WS_REASON_MAX) {
        length = PSTRHTTP__WS_REASON_MAX;
        while (length && ((unsigned char)reason[length] & 0xC0) == 0x80)
            length--;
    }
    if (length && !pstrhttp__utf8_valid(reason, length))
        length = 0;

    pstrhttp__ws_queue_close(ws, code, reason, length);
}

PSTR_API void *pstrhttp_ws_data(pstrhttp_ws_t *ws) {
    return ws ? ws->data : NULL;
}

PSTR_API void pstrhttp_ws_set_data(pstrhttp_ws_t *ws, void *data) {
    if (ws)
        ws->data = data;
}

PSTR_API void *pstrhttp_ws_get(pstrhttp_ws_t *ws, const pstrhttp_key_t *key) {
    return ws && key ? pstrhttp__route_value(ws->route, key) : NULL;
}
