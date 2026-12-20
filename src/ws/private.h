/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  What the WebSocket files share: the connection, the loop, and frames
    in the send queue. */

#ifndef PSTRHTTP_WS_PRIVATE_H
#define PSTRHTTP_WS_PRIVATE_H

#include "core/router.h"
#include "proto/wsframe.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/poller.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <iter/list.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

static inline ws_list conns(struct pstrhttp__wsloop *l) {
    return (ws_list)&l->conns;
}
static inline ws_list incoming(struct pstrhttp__wsloop *l) {
    return (ws_list)&l->incoming;
}
static inline ws_list graveyard(struct pstrhttp__wsloop *l) {
    return (ws_list)&l->graveyard;
}
static inline pending_list pending(struct pstrhttp__wsloop *l) {
    return (pending_list)&l->pending;
}

/** Allocates a frame: header, then `a` and `b` (either may be empty). */
struct out *pstrhttp__ws_make_frame(
    pstrhttp_t *srv,
    int opcode,
    const char *a,
    size_t aLength,
    const char *b,
    size_t bLength
);
void pstrhttp__ws_free_frame(pstrhttp_t *srv, struct out *o);

/** Queues our close frame, the last one, unless one is queued already.
    `code` 0 sends an empty close (the echo of one). Any thread. */
void pstrhttp__ws_queue_close(
    pstrhttp_ws_t *ws, int code, const char *reason, size_t length
);

/** Frees a connection that the loop doesn't have, or not anymore. */
void pstrhttp__ws_free(pstrhttp_ws_t *ws);

#endif /* PSTRHTTP_WS_PRIVATE_H */
