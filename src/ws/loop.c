/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The thread of WebSocket connections: input, output, timers and
    shutdown. See ws.c.
*/

#include "backend/backend.h"
#include "core/ctx.h"
#include "core/server.h"
#include "proto/syntax.h"
#include "proto/wsframe.h"
#include "ws/private.h"
#include "ws/ws.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/poller.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/list.h>
#include <string.h>

/** Time to wait for the peer's close frame after ours. */
#define CLOSE_TIMEOUT_MS 5000

/** Default for `limits.maxWsMessage`. */
#define DEFAULT_MAX_MESSAGE ((size_t)1 << 20)

/** Bytes read at once, and reads per event, so one busy connection
    doesn't starve the others. */
#define READ_CHUNK 16384
#define READS_PER_EVENT 8

#define EVENTS_MAX 64

/* ------------------------------------------------------------------------ */
/* Connections                                                              */
/* ------------------------------------------------------------------------ */

static void set_out(pstrhttp_ws_t *ws, bool on) {
    if (ws->wantOut == on || ws->pollId <= 0)
        return;
    ws->wantOut = on;
    pf_poller_modify(
        &ws->loop->poller, ws->pollId, PF_POLL_IN | (on ? PF_POLL_OUT : 0)
    );
}

/* Ends the connection: closes the transport and tells the user.
   `code` is reported when neither side's close frame says otherwise. */
static void finish(pstrhttp_ws_t *ws, int code) {
    struct pstrhttp__wsloop *l = ws->loop;
    const char *reason = "";
    size_t reasonLength = 0;
    pstring_t text;
    bool scheduled;

    if (ws->done)
        return;
    ws->done = true;
    pf_mtx_lock(&ws->lock);
    ws->state = WS_DONE;
    pf_mtx_unlock(&ws->lock);

    pf_mtx_lock(&l->lock);
    scheduled = ws->scheduled;
    if (scheduled) {
        listremove(pending(l), ws);
        ws->scheduled = false;
        l->pendingCount--;
    }
    pf_mtx_unlock(&l->lock);

    if (ws->pollId > 0) {
        pf_poller_remove(&l->poller, ws->pollId);
        ws->pollId = 0;
    }
    ws->release(ws->releaseData);

    if (ws->peerClosed) {
        code = ws->peerCode;
        reason = ws->peerReason;
        reasonLength = ws->peerReasonLength;
    } else if (ws->localCode) {
        code = ws->localCode;
        reason = ws->localReason;
        reasonLength = ws->localReasonLength;
    }

    listremove(conns(l), ws);
    listpush(graveyard(l), ws);

    if (ws->opened && ws->vt->close) {
        text = pstrhttp__slice(reason, reasonLength);
        ws->vt->close(ws, code, &text);
    }
}

/* Takes the next frame to write: a pong, a ping, or the first one queued.
   NULL if there is none. */
static struct out *next_frame(pstrhttp_ws_t *ws) {
    struct out *o;

    if (ws->pongPending) {
        ws->pongPending = false;
        o = pstrhttp__ws_make_frame(
            ws->srv, PSTRHTTP__WS_PONG, ws->pong, ws->pongLength, NULL, 0
        );
        if (o)
            return o;
    }
    if (ws->pingPending) {
        ws->pingPending = false;
        o = pstrhttp__ws_make_frame(
            ws->srv, PSTRHTTP__WS_PING, NULL, 0, NULL, 0
        );
        if (o)
            return o;
    }

    pf_mtx_lock(&ws->lock);
    o = ws->head;
    if (o) {
        ws->head = o->next;
        if (!ws->head)
            ws->tail = NULL;
        ws->queuedBytes -= o->length;
        ws->queuedFrames--;
    } else if (ws->state == WS_CLOSING) {
        /* The close frame couldn't be allocated. */
        ws->closeSent = true;
    }
    pf_mtx_unlock(&ws->lock);
    return o;
}

/* Writes queued frames until the socket would block. */
static void flush(pstrhttp_ws_t *ws, uint64_t now) {
    pstrhttp_t *srv = ws->srv;
    bool closing;

    /* The close timeout runs from when our close frame is queued, so a
       peer that stops reading can't hold the connection. */
    pf_mtx_lock(&ws->lock);
    closing = ws->state == WS_CLOSING;
    pf_mtx_unlock(&ws->lock);
    if (closing && !ws->deadline)
        ws->deadline = now + (uint64_t)CLOSE_TIMEOUT_MS * 1000000u;

    while (!ws->closeSent) {
        pf_ssize_t n;

        if (!ws->current) {
            ws->current = next_frame(ws);
            ws->offset = 0;
            if (!ws->current)
                break;
        }

        n = pf_send(
            ws->sock,
            ws->current->data + ws->offset,
            ws->current->length - ws->offset,
            MSG_NOSIGNAL
        );
        if (n == PF_EAGAIN) {
            set_out(ws, true);
            return;
        }
        if (n < 0) {
            finish(ws, PSTRHTTP__WS_ABNORMAL);
            return;
        }

        ws->offset += (size_t)n;
        if (ws->offset == ws->current->length) {
            if (ws->current->close)
                ws->closeSent = true;
            pstrhttp__ws_free_frame(srv, ws->current);
            ws->current = NULL;
        }
    }
    set_out(ws, false);

    if (ws->closeSent && (ws->peerClosed || ws->failing))
        finish(ws, PSTRHTTP__WS_ABNORMAL);
}

/* Parser callback: a message or a control frame. */
static int on_frame(void *user, int opcode, const char *data, size_t length) {
    pstrhttp_ws_t *ws = user;
    int state, rc;

    switch (opcode) {
    case PSTRHTTP__WS_TEXT:
    case PSTRHTTP__WS_BINARY:
        pf_mtx_lock(&ws->lock);
        state = ws->state;
        pf_mtx_unlock(&ws->lock);

        /* After our close frame, messages are dropped. */
        if (state != WS_OPEN || !ws->opened)
            return 0;
        rc = ws->vt->message(
            ws,
            opcode == PSTRHTTP__WS_TEXT ? PSTRHTTP_WS_TEXT : PSTRHTTP_WS_BINARY,
            data,
            length
        );
        if (rc)
            pstrhttp__ws_queue_close(ws, PSTRHTTP__WS_INTERNAL, NULL, 0);
        return 0;

    case PSTRHTTP__WS_PING:
        /* Only the latest ping needs an answer. */
        if (length)
            memcpy(ws->pong, data, length);
        ws->pongLength = length;
        ws->pongPending = true;
        return 0;

    case PSTRHTTP__WS_PONG:
        return 0;

    default: {
        const char *reason;
        size_t reasonLength;
        int code;

        /* Checked by the parser. */
        pstrhttp__wsf_close_parse(data, length, &code, &reason, &reasonLength);
        ws->peerClosed = true;
        ws->peerCode = code;
        ws->peerReasonLength = reasonLength;
        if (reasonLength)
            memcpy(ws->peerReason, reason, reasonLength);

        /* Echo the code; nothing is read after a close frame. */
        pstrhttp__ws_queue_close(
            ws, code == PSTRHTTP__WS_NO_STATUS ? 0 : code, NULL, 0
        );
        return ECONNRESET;
    }
    }
}

/* Feeds input to the parser. */
static void feed(pstrhttp_ws_t *ws, const char *data, size_t length) {
    int rc;

    if (ws->peerClosed || ws->failing)
        return; /* Dropped */

    rc = pstrhttp__wsf_feed(&ws->parser, data, length);
    if (rc && rc != ECONNRESET) {
        pstrhttp__log(
            ws->srv,
            PSTRHTTP_LOG_DEBUG,
            "WebSocket protocol error, closing with %d",
            ws->parser.closeCode
        );
        ws->failing = true;
        pstrhttp__ws_queue_close(ws, ws->parser.closeCode, NULL, 0);
    }
}

static void on_input(pstrhttp_ws_t *ws, uint64_t now) {
    char buf[READ_CHUNK];

    for (int i = 0; i < READS_PER_EVENT; i++) {
        pf_ssize_t n = pf_recv(ws->sock, buf, sizeof(buf), 0);

        if (n == PF_EAGAIN)
            break;
        if (n <= 0) {
            finish(ws, PSTRHTTP__WS_ABNORMAL);
            return;
        }
        ws->lastSeen = now;
        ws->pingOutstanding = false;
        feed(ws, buf, (size_t)n);
        if ((size_t)n < sizeof(buf))
            break;
    }
    flush(ws, now);
}

/* Starts a connection handed over by `pstrhttp__ws_attach`. */
static void start(struct pstrhttp__wsloop *l, pstrhttp_ws_t *ws, uint64_t now) {
    pstrhttp_ctx_t *ctx = ws->ctx;
    int rc = 0;

    ws->ctx = NULL;
    ctx->ws = NULL;
    ws->parser.fn = on_frame;
    ws->lastSeen = now;
    listpush(conns(l), ws);

    if (pf_socket_set_nonblocking(ws->sock, true) != 0
        || (ws->pollId = pf_poller_add_socket(
                &l->poller, ws->sock, PF_POLL_IN, ws
            ))
            <= 0) {
        pstrhttp__exchange_aborted(ctx);
        pstrhttp__exchange_done(ctx);
        finish(ws, PSTRHTTP__WS_ABNORMAL);
        return;
    }

    pf_mtx_lock(&ws->lock);
    ws->state = WS_OPEN;
    pf_mtx_unlock(&ws->lock);

    if (l->wentAway) {
        /* Shutdown began: no new connections. */
        pstrhttp__ws_queue_close(ws, PSTRHTTP__WS_GOING_AWAY, NULL, 0);
    } else if (ws->vt->open && (rc = ws->vt->open(ws, ctx)) != 0) {
        pstrhttp__ws_queue_close(ws, PSTRHTTP__WS_POLICY, NULL, 0);
    } else {
        ws->opened = true;
    }
    pstrhttp__exchange_done(ctx);

    if (ws->extraLength) {
        feed(ws, ws->extra, ws->extraLength);
        pstrhttp__free(ws->srv, ws->extra, ws->extraLength);
        ws->extra = NULL;
        ws->extraLength = 0;
    }
    flush(ws, now);
}

/* Pings quiet connections, drops dead ones and closing ones past their
   timeout. Returns the next deadline (0 if none). */
static uint64_t timers(struct pstrhttp__wsloop *l, uint64_t now) {
    uint64_t next = 0;

    LISTFOREACH_SAFE(conns(l), ws) {
        uint64_t ping = ws->lastSeen + l->idleNs / 2;
        uint64_t idle = ws->lastSeen + l->idleNs;
        uint64_t mine = idle;

        if (ws->deadline && now >= ws->deadline) {
            finish(ws, PSTRHTTP__WS_ABNORMAL);
            continue;
        }
        if (now >= idle) {
            finish(ws, PSTRHTTP__WS_ABNORMAL);
            continue;
        }
        if (!ws->pingOutstanding && !ws->closeSent) {
            if (now >= ping) {
                ws->pingPending = true;
                ws->pingOutstanding = true;
                flush(ws, now);
                if (ws->done)
                    continue;
            } else {
                mine = ping;
            }
        }
        if (ws->deadline && ws->deadline < mine)
            mine = ws->deadline;
        if (!next || mine < next)
            next = mine;
    }
    return next;
}

/* ------------------------------------------------------------------------ */
/* Thread                                                                   */
/* ------------------------------------------------------------------------ */

/* Starts the connections handed over since the last round. */
static void start_new(struct pstrhttp__wsloop *l, uint64_t now) {
    list_t storage = LIST_INIT;
    ws_list in = listinit(struct pstrhttp_ws_t, link, &storage);
    pstrhttp_ws_t *ws;

    pf_mtx_lock(&l->lock);
    while ((ws = listshift(incoming(l))))
        listpush(in, ws);
    pf_mtx_unlock(&l->lock);

    while ((ws = listshift(in)))
        start(l, ws, now);
}

/* Writes what was scheduled. A connection stays linked in `pending` until
   it is taken off under the lock, as a sender may schedule it again right
   after; the budget keeps busy senders from holding the loop here. */
static void flush_pending(struct pstrhttp__wsloop *l, uint64_t now) {
    size_t budget;

    pf_mtx_lock(&l->lock);
    budget = l->pendingCount;
    pf_mtx_unlock(&l->lock);

    while (budget--) {
        pstrhttp_ws_t *ws;

        pf_mtx_lock(&l->lock);
        ws = listshift(pending(l));
        if (ws) {
            ws->scheduled = false;
            l->pendingCount--;
        }
        pf_mtx_unlock(&l->lock);
        if (!ws)
            break;
        if (!ws->done)
            flush(ws, now);
    }
}

static void check_shutdown(struct pstrhttp__wsloop *l) {
    if (PF_ATOMIC_LOAD(&l->goingAway) && !l->wentAway) {
        l->wentAway = true;
        LISTFOREACH_SAFE(conns(l), it) {
            pstrhttp__ws_queue_close(it, PSTRHTTP__WS_GOING_AWAY, NULL, 0);
        }
    }
    if (PF_ATOMIC_LOAD(&l->abort) || PF_ATOMIC_LOAD(&l->stop)) {
        LISTFOREACH_SAFE(conns(l), it) { finish(it, PSTRHTTP__WS_GOING_AWAY); }
    }
}

/* True if no connection is left or on its way. */
static bool is_empty(struct pstrhttp__wsloop *l) {
    bool empty;

    pf_mtx_lock(&l->lock);
    empty = listisempty(incoming(l));
    pf_mtx_unlock(&l->lock);
    return empty && listisempty(conns(l));
}

static int loop_main(void *arg) {
    struct pstrhttp__wsloop *l = arg;
    pf_poll_event_t ev[EVENTS_MAX];
    uint64_t next = 0;

    for (;;) {
        uint64_t now = pf_time_ns();
        int64_t timeout = next ? (next > now ? (int64_t)(next - now) : 0) : -1;
        pstrhttp_ws_t *ws;
        int n;

        n = pf_poller_wait_ns(&l->poller, ev, EVENTS_MAX, timeout);
        now = pf_time_ns();

        for (int i = 0; i < n; i++) {
            ws = ev[i].data;
            if (ev[i].id == 0 || !ws || ws->done || ev[i].id != ws->pollId)
                continue;
            if (ev[i].events & (PF_POLL_IN | PF_POLL_HUP | PF_POLL_ERR))
                on_input(ws, now);
            if (!ws->done && (ev[i].events & PF_POLL_OUT))
                flush(ws, now);
        }

        start_new(l, now);
        flush_pending(l, now);

        check_shutdown(l);
        next = timers(l, now);

        /* Freed only now: events of this batch can't see them. */
        while ((ws = listshift(graveyard(l))))
            pstrhttp__ws_free(ws);

        if (PF_ATOMIC_LOAD(&l->stop) && is_empty(l))
            break;
    }
    return 0;
}

int pstrhttp__wsloop_start(pstrhttp_t *srv) {
    const struct pstrhttp_limits *lim = &srv->opt.limits;
    struct pstrhttp__wsloop *l;

    l = pstrhttp__alloc(srv, sizeof(*l));
    if (!l)
        return ENOMEM;
    memset(l, 0, sizeof(*l));
    l->srv = srv;
    l->maxMessage = lim->maxWsMessage ? lim->maxWsMessage : DEFAULT_MAX_MESSAGE;
    l->idleNs = (uint64_t)pstrhttp__timeout(
                    lim->idleTimeoutMs, PSTRHTTP__DEFAULT_IDLE_MS
                )
        * 1000000u;
    listinit(struct pstrhttp_ws_t, link, &l->incoming);
    listinit(struct pstrhttp_ws_t, pendingLink, &l->pending);
    listinit(struct pstrhttp_ws_t, link, &l->conns);
    listinit(struct pstrhttp_ws_t, link, &l->graveyard);
    PF_ATOMIC_STORE(&l->goingAway, 0);
    PF_ATOMIC_STORE(&l->abort, 0);
    PF_ATOMIC_STORE(&l->stop, 0);

    if (pf_mtx_init(&l->lock, pf_mtx_plain) != pf_thrd_success)
        goto fail_alloc;
    if (pf_poller_init(&l->poller, srv->allocator) != 0)
        goto fail_lock;
    if (pf_thrd_create(&l->thread, loop_main, l) != pf_thrd_success)
        goto fail_poller;

    srv->wsloop = l;
    return 0;

fail_poller:
    pf_poller_free(&l->poller);
fail_lock:
    pf_mtx_destroy(&l->lock);
fail_alloc:
    pstrhttp__free(srv, l, sizeof(*l));
    return ENOMEM;
}

void pstrhttp__wsloop_stop(pstrhttp_t *srv) {
    struct pstrhttp__wsloop *l = srv->wsloop;

    if (!l)
        return;
    PF_ATOMIC_STORE(&l->stop, 1);
    pf_poller_wake(&l->poller);
    pf_thrd_join(l->thread, NULL);

    pf_poller_free(&l->poller);
    pf_mtx_destroy(&l->lock);
    pstrhttp__free(srv, l, sizeof(*l));
    srv->wsloop = NULL;
}

void pstrhttp__ws_going_away(pstrhttp_t *srv) {
    struct pstrhttp__wsloop *l = srv->wsloop;

    if (l) {
        PF_ATOMIC_STORE(&l->goingAway, 1);
        pf_poller_wake(&l->poller);
    }
}

void pstrhttp__ws_abort(pstrhttp_t *srv) {
    struct pstrhttp__wsloop *l = srv->wsloop;

    if (l) {
        PF_ATOMIC_STORE(&l->abort, 1);
        pf_poller_wake(&l->poller);
    }
}
