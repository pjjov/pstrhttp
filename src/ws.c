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
*/

#include "backend.h"
#include "internal.h"
#include "wsframe.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/poller.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/list.h>
#include <limits.h>
#include <string.h>

/** Queued frames and bytes before `pstrhttp_ws_send` gets EAGAIN. A send
    to an empty queue is always taken. */
#define QUEUE_FRAMES 256
#define QUEUE_BYTES ((size_t)1 << 20)

/** Time to wait for the peer's close frame after ours. */
#define CLOSE_TIMEOUT_MS 5000

/** Default for `limits.idleTimeoutMs` and `maxWsMessage`. */
#define DEFAULT_IDLE_MS 60000
#define DEFAULT_MAX_MESSAGE ((size_t)1 << 20)

/** Bytes read at once, and reads per event, so one busy connection
    doesn't starve the others. */
#define READ_CHUNK 16384
#define READS_PER_EVENT 8

#define EVENTS_MAX 64

/** A frame ready to write. */
struct out {
    struct out *next;
    size_t length;
    bool close; /** The close frame: nothing follows it */
    char data[];
};

/** Connection states, `ws->state`, under `ws->lock`. */
enum {
    WS_NEW,     /** Prepared, not yet open */
    WS_OPEN,    /** Sends are taken */
    WS_CLOSING, /** Our close frame is queued: sends get EPIPE */
    WS_DONE,    /** Finished; freed after the current batch */
};

struct pstrhttp_ws_t {
    pstrhttp_t *srv;
    struct pstrhttp__wsloop *loop;
    const struct pstrhttp__route *route;
    const struct pstrhttp_ws_vt *vt;
    void *data;

    /* Handshake and transport. */
    char accept[PSTRHTTP__WS_ACCEPT_LENGTH + 1];
    pstrhttp_ctx_t *ctx; /** The upgrade request, until `open` */
    pf_socket_t sock;
    void (*release)(void *);
    void *releaseData;
    char *extra; /** Bytes read past the request, fed first */
    size_t extraLength;
    int pollId;
    bool wantOut;

    struct pstrhttp__wsf parser;

    /* Shared with senders, under `lock`. */
    pf_mtx_t lock;
    int state;
    struct out *head, *tail;
    size_t queuedBytes, queuedFrames;
    int localCode; /** Code of our close frame, 0 if none */
    char localReason[PSTRHTTP__WS_REASON_MAX];
    size_t localReasonLength;

    /** On the loop's pending list; under the loop's lock. */
    bool scheduled;
    list_node_t pendingLink;

    /* Loop only. */
    list_node_t link; /** Incoming, connections, or graveyard */
    struct out *current;
    size_t offset;
    bool done;       /** Finished (`state` is WS_DONE) */
    bool opened;     /** `open` accepted: `close` is owed */
    bool peerClosed; /** The peer's close frame arrived */
    bool closeSent;  /** Ours went out */
    bool failing;    /** Protocol error: close as soon as ours is out */
    bool pongPending, pingPending, pingOutstanding;
    char pong[PSTRHTTP__WS_CONTROL_MAX];
    size_t pongLength;
    uint64_t lastSeen; /** Last input, for pings and the idle timeout */
    uint64_t deadline; /** Close timeout, 0 if none */
    int peerCode;
    char peerReason[PSTRHTTP__WS_REASON_MAX];
    size_t peerReasonLength;
};

typedef list(struct pstrhttp_ws_t, link) ws_list;
typedef list(struct pstrhttp_ws_t, pendingLink) pending_list;

struct pstrhttp__wsloop {
    pstrhttp_t *srv;
    pf_poller_t poller;
    pf_thrd_t thread;
    size_t maxMessage;
    uint64_t idleNs;

    /* Under `lock`. */
    pf_mtx_t lock;
    list_t incoming;
    list_t pending;
    size_t pendingCount;

    PF_ATOMIC(int) goingAway;
    PF_ATOMIC(int) abort;
    PF_ATOMIC(int) stop;

    /* Loop only. */
    list_t conns;
    list_t graveyard;
    bool wentAway;
};

static ws_list conns(struct pstrhttp__wsloop *l) { return (ws_list)&l->conns; }
static ws_list incoming(struct pstrhttp__wsloop *l) {
    return (ws_list)&l->incoming;
}
static ws_list graveyard(struct pstrhttp__wsloop *l) {
    return (ws_list)&l->graveyard;
}
static pending_list pending(struct pstrhttp__wsloop *l) {
    return (pending_list)&l->pending;
}

/* ------------------------------------------------------------------------ */
/* Frames and the queue                                                     */
/* ------------------------------------------------------------------------ */

/* Allocates a frame: header, then `a` and `b` (either may be empty). */
static struct out *make_frame(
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

static void free_frame(pstrhttp_t *srv, struct out *o) {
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

/* Queues our close frame, the last one, unless one is queued already.
   `code` 0 sends an empty close (the echo of one). Any thread. */
static void queue_close(
    pstrhttp_ws_t *ws, int code, const char *reason, size_t length
) {
    pstrhttp_t *srv = ws->srv; /* `ws` isn't touched after the unlock */
    unsigned char payload[2];
    struct out *o;

    if (length > PSTRHTTP__WS_REASON_MAX)
        length = PSTRHTTP__WS_REASON_MAX;
    payload[0] = (unsigned char)(code >> 8);
    payload[1] = (unsigned char)code;
    o = make_frame(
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
        free_frame(srv, o);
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
    o = make_frame(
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
        free_frame(srv, o);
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

    queue_close(ws, code, reason, length);
}

PSTR_API void *pstrhttp_ws_data(pstrhttp_ws_t *ws) {
    return ws ? ws->data : NULL;
}

PSTR_API void pstrhttp_ws_set_data(pstrhttp_ws_t *ws, void *data) {
    if (ws)
        ws->data = data;
}

PSTR_API void *pstrhttp_ws_get(pstrhttp_ws_t *ws, const pstrhttp_key_t *key) {
    pstrhttp__key k = key;
    void **value;

    if (!ws || !key)
        return NULL;
    value = dictptr(ws->route->values, &k);
    return value ? *value : NULL;
}

/* ------------------------------------------------------------------------ */
/* Handshake                                                                */
/* ------------------------------------------------------------------------ */

/* True if the comma-separated header `name` has the token `token`. */
static bool has_token(
    pstrhttp_ctx_t *ctx, const char *name, const char *token
) {
    size_t length = strlen(token);
    const pstring_t *h;

    for (size_t i = 0; (h = pstrhttp_header(ctx, name, i)); i++) {
        const char *p = pstrbuf(h), *end = p + pstrlen(h);

        while (p < end) {
            const char *start, *stop;
            pstring_t t;

            while (p < end && (*p == ' ' || *p == '\t' || *p == ','))
                p++;
            start = p;
            while (p < end && *p != ',')
                p++;
            stop = p;
            while (stop > start && (stop[-1] == ' ' || stop[-1] == '\t'))
                stop--;

            pstrwrapb(
                &t,
                (char *)start,
                (size_t)(stop - start),
                (size_t)(stop - start)
            );
            if (pstrhttp__casecmp(&t, token, length))
                return true;
        }
    }
    return false;
}

static void ws_free(pstrhttp_ws_t *ws);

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
        ws_free(ctx->ws);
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

/* ------------------------------------------------------------------------ */
/* Loop: connections                                                        */
/* ------------------------------------------------------------------------ */

static void ws_free(pstrhttp_ws_t *ws) {
    pstrhttp_t *srv = ws->srv;
    struct out *o, *next;

    for (o = ws->head; o; o = next) {
        next = o->next;
        free_frame(srv, o);
    }
    free_frame(srv, ws->current);
    if (ws->extra)
        pstrhttp__free(srv, ws->extra, ws->extraLength);
    pstrhttp__wsf_free(&ws->parser);
    pf_mtx_destroy(&ws->lock);
    pstrhttp__free(srv, ws, sizeof(*ws));
}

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
        pstrwrapb(&text, (char *)reason, reasonLength, reasonLength);
        ws->vt->close(ws, code, &text);
    }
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
            if (ws->pongPending) {
                ws->current = make_frame(
                    srv, PSTRHTTP__WS_PONG, ws->pong, ws->pongLength, NULL, 0
                );
                ws->pongPending = false;
            } else if (ws->pingPending) {
                ws->current = make_frame(
                    srv, PSTRHTTP__WS_PING, NULL, 0, NULL, 0
                );
                ws->pingPending = false;
            } else {
                pf_mtx_lock(&ws->lock);
                ws->current = ws->head;
                if (ws->current) {
                    ws->head = ws->current->next;
                    if (!ws->head)
                        ws->tail = NULL;
                    ws->queuedBytes -= ws->current->length;
                    ws->queuedFrames--;
                } else if (ws->state == WS_CLOSING) {
                    /* The close frame couldn't be allocated. */
                    ws->closeSent = true;
                }
                pf_mtx_unlock(&ws->lock);
            }
            if (!ws->current)
                break;
            ws->offset = 0;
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
            free_frame(srv, ws->current);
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
            queue_close(ws, PSTRHTTP__WS_INTERNAL, NULL, 0);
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
        queue_close(ws, code == PSTRHTTP__WS_NO_STATUS ? 0 : code, NULL, 0);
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
        queue_close(ws, ws->parser.closeCode, NULL, 0);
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
        queue_close(ws, PSTRHTTP__WS_GOING_AWAY, NULL, 0);
    } else if (ws->vt->open && (rc = ws->vt->open(ws, ctx)) != 0) {
        queue_close(ws, 1008, NULL, 0);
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
/* Loop: thread                                                             */
/* ------------------------------------------------------------------------ */

static int loop_main(void *arg) {
    struct pstrhttp__wsloop *l = arg;
    list_t inStorage = LIST_INIT;
    ws_list in = listinit(struct pstrhttp_ws_t, link, &inStorage);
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

        /* New connections, then scheduled writes. A connection stays
           linked in `pending` until it is taken off under the lock, as
           a sender may schedule it again right after; the budget keeps
           busy senders from holding the loop here. */
        pf_mtx_lock(&l->lock);
        while ((ws = listshift(incoming(l))))
            listpush(in, ws);
        pf_mtx_unlock(&l->lock);

        while ((ws = listshift(in)))
            start(l, ws, now);

        pf_mtx_lock(&l->lock);
        n = (int)(l->pendingCount < INT_MAX ? l->pendingCount : INT_MAX);
        pf_mtx_unlock(&l->lock);
        while (n-- > 0) {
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

        if (PF_ATOMIC_LOAD(&l->goingAway) && !l->wentAway) {
            l->wentAway = true;
            LISTFOREACH_SAFE(conns(l), it) {
                queue_close(it, PSTRHTTP__WS_GOING_AWAY, NULL, 0);
            }
        }
        if (PF_ATOMIC_LOAD(&l->abort) || PF_ATOMIC_LOAD(&l->stop)) {
            LISTFOREACH_SAFE(conns(l), it) {
                finish(it, PSTRHTTP__WS_GOING_AWAY);
            }
        }

        next = timers(l, now);

        /* Freed only now: events of this batch can't see them. */
        while ((ws = listshift(graveyard(l))))
            ws_free(ws);

        if (PF_ATOMIC_LOAD(&l->stop) && listisempty(conns(l))) {
            pf_mtx_lock(&l->lock);
            n = listisempty(incoming(l));
            pf_mtx_unlock(&l->lock);
            if (n)
                break;
        }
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
    l->idleNs = (uint64_t)(lim->idleTimeoutMs ? lim->idleTimeoutMs
                                              : DEFAULT_IDLE_MS)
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
