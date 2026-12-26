/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Contexts: the state of one exchange, their pool, and the ones held
    past the end of their exchange. */

#ifndef PSTRHTTP_CTX_H
#define PSTRHTTP_CTX_H

#include "core/router.h"
#include "core/tree.h"
#include "proto/syntax.h"

#include <allocator_arena.h>
#include <cpolyfill/atomic.h>
#include <stdint.h>

struct pstrhttp__backend;
struct pstrhttp__cors;
struct pstrhttp__mp;

/** A header, query parameter or cookie: slices or arena strings. */
typedef struct pstrhttp__header {
    pstring_t name;
    pstring_t value;
} pstrhttp__header;

/** A call for the end of an exchange, in its arena. */
struct pstrhttp__deferred {
    pstrhttp_free_fn *fn;
    void *value;
    struct pstrhttp__deferred *next;
};

/** Steps of the pipeline, in order. ERROR runs before AFTER. */
enum pstrhttp__stage {
    PSTRHTTP__STAGE_BEFORE,
    PSTRHTTP__STAGE_BODY,
    PSTRHTTP__STAGE_HANDLER,
    PSTRHTTP__STAGE_ERROR,
    PSTRHTTP__STAGE_AFTER,
    PSTRHTTP__STAGE_SEND,
    PSTRHTTP__STAGE_DONE,
};

/** State of the request body. */
enum pstrhttp__input {
    PSTRHTTP__INPUT_NONE,    /** The request has no body */
    PSTRHTTP__INPUT_WAITING, /** A body follows, the core hasn't asked yet */
    PSTRHTTP__INPUT_READING, /** The backend feeds `pstrhttp__exchange_body` */
    PSTRHTTP__INPUT_DONE,    /** Complete */
    PSTRHTTP__INPUT_DISCARD, /** Not wanted: the backend drops the rest */
};

/** Suspension of a step, `ctx->suspend`. */
enum pstrhttp__suspend {
    PSTRHTTP__SUSP_NONE,
    PSTRHTTP__SUSP_SET,     /** `pstrhttp_suspend` called, step running */
    PSTRHTTP__SUSP_PARKED,  /** The backend parked the connection */
    PSTRHTTP__SUSP_RESUMED, /** `pstrhttp_resume` stored the result */
    /** Shutdown gave up on the parked exchange: the connection is gone
        and `pstrhttp_resume` returns the context to the pool. */
    PSTRHTTP__SUSP_CANCELLED,
};

struct pstrhttp_ctx_t {
    pstrhttp_t *srv;
    const struct pstrhttp__backend *backend; /** Owns the connection */
    void *conn;                              /** Backend connection */
    const struct pstrhttp__route *route; /** Matched, or `&srv->unmatched` */

    /** Cleared after each exchange; its first blocks are kept. */
    arena_allocator_t arena;
    pstrhttp_ctx_t *nextFree; /** Pool link */

    /* Request. Strings are copies in the arena. */
    unsigned method;
    pstring_t methodName;
    pstring_t target;
    pstring_t path;      /** Normalized, empty if the target is invalid */
    const char *invalid; /** Why the request gets 400, or NULL */
    unsigned allowed;    /** If no route matched: methods for 405 */
    pstring_t remoteAddr;
    bool secure;
    vec(pstrhttp__header) headers;
    pstring_t *params; /** Values, in the order of `route->params` */
    size_t paramCount;
    vec(pstrhttp__header) query;   /** NULL until first used */
    vec(pstrhttp__header) cookies; /** NULL until first used */
    pstring_t requestId;           /** Empty until first used */
    pstring_t bearer;              /** Slice set by `pstrhttp_bearer` */

    /* CORS (cors.c): the hook ran, and the settings for a preflight
       the root pipeline answers. */
    bool corsDone;
    const struct pstrhttp__cors *preflight;

    bool noLayout; /** Pages are sent without it, set by view.c */

    bool compressDone; /** compress.c saw the response */

    /* Request body. */
    enum pstrhttp__input input;
    bool hasLength; /** `Content-Length` was sent */
    uint64_t contentLength;
    uint64_t received;
    uint64_t bodyLimit;      /** Of the current route and body mode */
    int bodyError;           /** Failure while reading, raised at BODY */
    struct pstrhttp__mp *mp; /** Multipart parser, in the arena */
    pstring_t body;          /** Buffered body, owned, arena allocator */

    /* Response. */
    int status;
    vec(pstrhttp__header) resHeaders;
    pstring_t resBody; /** Owned, arena allocator */

    /** File body from `pstrhttp_send_fd`, -1 if none; replaces `resBody`.
        Owned by the context until the backend's `send` takes it (and sets
        -1); closed with the context otherwise. */
    int resFd;
    uint64_t resOffset;
    uint64_t resLength;

    /** Stream from `pstrhttp_stream`, in the arena; NULL if none. It
        outlives the exchange until `pstrhttp_stream_end`. `streaming` is
        false once another body replaced it (an error response): then the
        stream only waits for its end. */
    pstrhttp_stream_t *stream;
    bool streaming;

    /** WebSocket connection prepared by the handshake, until the backend
        attaches the socket (`pstrhttp__ws_attach`); freed with the
        exchange if it never does. */
    pstrhttp_ws_t *ws;

    /** Per-request values (`free` unused), NULL until first set. */
    vec(pstrhttp__value) values;

    /** From `pstrhttp_defer`, the last one first. */
    struct pstrhttp__deferred *deferred;

    /* Failure, from `pstrhttp_throw` or an errno result. */
    bool failed;
    int errStatus;
    int errnum;
    bool hasMessage;
    pstring_t errMessage;
    bool errorRan; /** ERROR hooks already ran once */

    /** Data of the hook running now, see `pstrhttp__hook`. */
    void *hookData;

    /* Pipeline cursor. */
    enum pstrhttp__stage stage;
    size_t index;      /** Next hook of the current stage */
    size_t afterIndex; /** AFTER hook to continue with after ERROR */
    size_t depthLimit; /** ERROR and AFTER skip hooks deeper than this */

    /* Worker handoff. `offloaded`: the backend parked the connection so a
       worker runs the steps; `onWorker`: the pipeline runs on a worker.
       Both are cleared when the backend runs the exchange again. */
    bool offloaded;
    bool onWorker;

    /** `pstrhttp__suspend`; `resumeResult` is published by it. */
    PF_ATOMIC(int) suspend;
    int resumeResult;

    PF_ATOMIC(int) aborted;
};

/** Prepares the context pool. Returns 0 or ENOMEM. */
int pstrhttp__pool_init(pstrhttp_t *srv);

/** Takes a context from the pool, or makes one. NULL without memory. */
pstrhttp_ctx_t *pstrhttp__ctx_get(pstrhttp_t *srv);

/** Ends a context: runs the deferred calls, clears the arena and returns
    it to the pool. Every exchange ends here. */
void pstrhttp__ctx_put(pstrhttp_ctx_t *ctx);

/** Frees the idle contexts of a server. */
void pstrhttp__pool_free(pstrhttp_t *srv);

/** Counts a context held by the user past its exchange: one cancelled
    by shutdown (until `pstrhttp_resume`) or one with a stream (until
    `pstrhttp_stream_end`). */
void pstrhttp__orphan_add(pstrhttp_t *srv);

/** Takes back an `orphan_add`. */
void pstrhttp__orphan_remove(pstrhttp_t *srv);

/** Returns a held context to the pool (through `pstrhttp__stream_done`
    if it has a stream) and stops counting it. */
void pstrhttp__orphan_done(pstrhttp_ctx_t *ctx);

/** Waits until every held context was released. */
void pstrhttp__orphans_wait(pstrhttp_t *srv);

/** Returns the arena of a context. */
static inline allocator_t *pstrhttp__ctx_arena(pstrhttp_ctx_t *ctx) {
    return &ctx->arena.alloc;
}

/** Copies `length` bytes into the context arena, NUL-terminated.
    Returns 0 or ENOMEM. */
static inline int pstrhttp__ctx_strdup(
    pstrhttp_ctx_t *ctx, pstring_t *out, const char *str, size_t length
) {
    return pstrhttp__copy(pstrhttp__ctx_arena(ctx), out, str, length);
}

#endif /* PSTRHTTP_CTX_H */
