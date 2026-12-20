/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Private types shared by the core and the backends.

    Fields are added as milestones need them; see CLAUDE.md for the
    planned shape. Nothing here is part of the ABI.
*/

#ifndef PSTRHTTP_INTERNAL_H
#define PSTRHTTP_INTERNAL_H

#include "syntax.h"

#include <pstring/http.h>

#include <allocator.h>
#include <allocator_arena.h>
#include <cpolyfill/atomic.h>
#include <cpolyfill/threads.h>
#include <iter/channel.h>
#include <iter/dict.h>
#include <iter/vec.h>
#include <limits.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdbool.h>
#include <time.h>

struct pstrhttp__backend;
struct pstrhttp__cors;
struct pstrhttp__wsloop;
struct pstrhttp__mp;
struct pstrhttp__rnode;

/** `srv->stopTimeout` before `pstrhttp_stop`. */
#define PSTRHTTP__NO_STOP UINT_MAX

/** Default limit of buffered request bodies. */
#define PSTRHTTP__DEFAULT_MAX_BODY ((size_t)1 << 20)

/** Idle contexts kept for reuse in each shard of the pool, and the arena
    size above which a context's arena is released instead of kept. */
#define PSTRHTTP__POOL_SHARDS 8
#define PSTRHTTP__POOL_MAX 64
#define PSTRHTTP__POOL_ARENA_MAX ((size_t)64 << 10)

/** A hook and its data, which built-in middleware (security.c) reads
    from `ctx->hookData` while it runs; NULL for `pstrhttp_use`. */
typedef struct pstrhttp__hook {
    pstrhttp_fn *fn;
    void *data;
} pstrhttp__hook;

/* libiter needs a plain type name for pointers. */
typedef const pstrhttp_key_t *pstrhttp__key;

/** A value attached to a node with `pstrhttp_set`. */
typedef struct pstrhttp__value {
    pstrhttp__key key;
    void *value;
    pstrhttp_free_fn *free;
} pstrhttp__value;

/** A header, query parameter or cookie: slices or arena strings. */
typedef struct pstrhttp__header {
    pstring_t name;
    pstring_t value;
} pstrhttp__header;

/** Kinds of tree nodes. */
enum pstrhttp__node_kind {
    PSTRHTTP__NODE_DEAD, /** Returned by builders after an error */
    PSTRHTTP__NODE_ROOT,
    PSTRHTTP__NODE_GROUP,
    PSTRHTTP__NODE_ROUTE,
    PSTRHTTP__NODE_STATIC,
    PSTRHTTP__NODE_WS,
};

/** How a route receives its request body. */
enum pstrhttp__body {
    PSTRHTTP__BODY_BUFFER,
    PSTRHTTP__BODY_STREAM,
    PSTRHTTP__BODY_MULTIPART,
};

struct pstrhttp_node_t {
    pstrhttp_t *srv;
    pstrhttp_node_t *parent;
    enum pstrhttp__node_kind kind;

    pstring_t prefix; /** Path relative to the parent, a slice in the arena */
    pstring_t name;   /** Empty if unnamed, a slice in the arena */

    vec(pstrhttp__hook) hooks[3]; /** Indexed by `pstrhttp_phase` */
    vec(pstrhttp__value) values;
    vec(pstrhttp__key) required;

    /** Body limit for this node and its descendants, if `hasBodyLimit`. */
    bool hasBodyLimit;
    size_t bodyLimit;

    /* Routes, static file trees and WebSocket endpoints. */
    unsigned methods;
    pstrhttp_fn *handler;
    enum pstrhttp__body bodyMode;
    void (*bodyFn)(void); /** `pstrhttp_data_fn` or `pstrhttp_part_fn` */
    size_t bodyStreamLimit;
    pstring_t dir; /** Static: directory, a slice in the arena */
    unsigned fileFlags;
    const struct pstrhttp_ws_vt *ws;

    struct pstrhttp__route *compiled;
};

/** A route as the router sees it, built once the tree is complete. */
struct pstrhttp__route {
    const pstrhttp_node_t *node; /** NULL for unmatched requests */
    pstring_t pattern;           /** Full path pattern, for messages */

    /* Hooks of the node and its ancestors: before root to leaf, after
       and error leaf to root. */
    vec(pstrhttp__hook) before;
    vec(pstrhttp__hook) after;
    vec(pstrhttp__hook) error;

    /* Depth of the node of each hook above (root = 0), so a failure or
       `PSTRHTTP_END` only runs ERROR and AFTER hooks of the nodes the
       request reached. */
    vec(size_t) beforeDepth;
    vec(size_t) afterDepth;
    vec(size_t) errorDepth;

    /** Values of the node and its ancestors, the nearest one winning. */
    dict(pstrhttp__key, void *) values;

    /** Names of the captured parameters, in path order. */
    vec(pstring_t) params;

    size_t bodyLimit;
};

/** Returns the value of `key` for a route, or NULL. */
static inline void *pstrhttp__route_value(
    const struct pstrhttp__route *route, const pstrhttp_key_t *key
) {
    void **value = dictptr(route->values, &key);
    return value ? *value : NULL;
}

/** Result of `pstrhttp__router_match`. */
struct pstrhttp__match {
    const struct pstrhttp__route *route; /** NULL if nothing matched */
    unsigned allowed; /** If no route: methods the path would accept */
    size_t paramCount;
};

/** Lifecycle of a server. */
enum pstrhttp__state {
    PSTRHTTP__INIT,    /** Inside `pstrhttp_open`: the tree may change */
    PSTRHTTP__READY,   /** Open, not serving */
    PSTRHTTP__RUNNING, /** Inside `run`, or after `start` */
    PSTRHTTP__STOPPED,
};

/** A call for the end of an exchange, in its arena. */
struct pstrhttp__deferred {
    pstrhttp_free_fn *fn;
    void *value;
    struct pstrhttp__deferred *next;
};

/** A shard of the context pool. */
union pstrhttp__pool {
    struct {
        pf_mtx_t lock;
        pstrhttp_ctx_t *first;
        size_t size;
    } s;
    char pad[128]; /** Keeps shards out of each other's cache lines */
};

struct pstrhttp_t {
    struct pstrhttp_opt opt; /** Copy; strings still belong to the user */
    allocator_t *allocator;
    enum pstrhttp__state state;

    /** Holds the tree, the router and their strings until `close`. */
    arena_allocator_t arena;

    /** First builder error (sticky), 0 if none. */
    int error;

    pstrhttp_node_t root;
    pstrhttp_node_t dead;

    /** Every node except root and dead, in creation order. */
    vec(pstrhttp_node_t *) nodes;

    /* Router, built by `pstrhttp__compile`. */
    struct pstrhttp__rnode *router;
    struct pstrhttp__route unmatched; /** Root pipeline for 404 and 405 */
    size_t maxParams;

    const struct pstrhttp__backend *backend;
    void *backendData;

    /** Idle contexts, see ctx.c. */
    union pstrhttp__pool pool[PSTRHTTP__POOL_SHARDS];
    size_t poolShards; /** Initialized ones */

    /* Cancelled exchanges still waiting for `pstrhttp_resume`, which
       `close` waits for. */
    pf_mtx_t orphanLock;
    pf_cnd_t orphanCond;
    size_t orphans;

    /* Worker pool (worker.c), only with `opt.workers > 0`. */
    channel(pstrhttp_ctx_t *) work;
    pf_thrd_t *workers;
    size_t workerCount;

    /** Smallest timeout given to `pstrhttp_stop`, `PSTRHTTP__NO_STOP`
        until then. Lock-free, so `pstrhttp_stop` is async-signal-safe. */
    PF_ATOMIC(unsigned) stopTimeout;

    /** WebSocket connections (ws.c), if the tree has WebSocket nodes. */
    bool hasWs;
    struct pstrhttp__wsloop *wsloop;

    /* Generated request IDs: a random base and a counter. */
    uint64_t idBase;
    PF_ATOMIC(uint64_t) idCounter;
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

    /* CORS (security.c): the hook ran, and the settings for a preflight
       the root pipeline answers. */
    bool corsDone;
    const struct pstrhttp__cors *preflight;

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

/** A request as parsed by a backend, handed to `pstrhttp__exchange_begin`.
    Strings only need to live until that call returns. Whether a body
    follows is read from `Content-Length` and `Transfer-Encoding`. */
struct pstrhttp__request {
    pstring_t method;
    pstring_t target; /** Raw request target */
    const pstring_t *headerNames;
    const pstring_t *headerValues;
    size_t headerCount;
    pstring_t remoteAddr;
    bool secure;
};

/* Allocation helpers on the server allocator. */
void *pstrhttp__alloc(pstrhttp_t *srv, size_t size);
void pstrhttp__free(pstrhttp_t *srv, void *ptr, size_t size);

/** Returns the arena of the server. */
static inline allocator_t *pstrhttp__arena(pstrhttp_t *srv) {
    return &srv->arena.alloc;
}

/** Copies `length` bytes into the server arena, NUL-terminated, and
    makes `out` a slice of the copy. Returns 0 or ENOMEM. */
static inline int pstrhttp__strdup(
    pstrhttp_t *srv, pstring_t *out, const char *str, size_t length
) {
    return pstrhttp__copy(pstrhttp__arena(srv), out, str, length);
}

/** Logs a formatted message to the server log sink, if any. */
void pstrhttp__log(pstrhttp_t *srv, int level, const char *format, ...);

/** Records a builder error once; later calls keep the first. Logs the
    message. Returns the sticky error. */
int pstrhttp__fail(pstrhttp_t *srv, int error, const char *format, ...);

/* Server construction without a backend, used by `pstrhttp_open` and by
   the tests: allocates the server and runs the initialization callback
   and `pstrhttp__compile`. Returns 0 or an errno code. */
int pstrhttp__build(const struct pstrhttp_opt *opt, pstrhttp_t **out);

/** Frees a server that has no backend state (or whose backend state was
    already destroyed), calling the value destructors. */
void pstrhttp__destroy(pstrhttp_t *srv);

/* Tree (tree.c) */

/** Initializes the root and dead nodes of a new server. */
void pstrhttp__tree_init(pstrhttp_t *srv);

/** Frees the containers of every node and calls value destructors. */
void pstrhttp__tree_free(pstrhttp_t *srv);

/** For builders outside tree.c: returns the server if `node` accepts
    builder calls (logging why not), else NULL; then return
    `pstrhttp__sticky(node)`. */
pstrhttp_t *pstrhttp__usable(pstrhttp_node_t *node, const char *call);
int pstrhttp__sticky(pstrhttp_node_t *node);

/** Records a builder error with the call and the node's path. */
int pstrhttp__fail_at(
    pstrhttp_node_t *node, int error, const char *call, const char *why
);

/** `pstrhttp_use` with hook data, logging errors as `call`. */
int pstrhttp__use(
    pstrhttp_node_t *node,
    enum pstrhttp_phase phase,
    pstrhttp_fn *hook,
    void *data,
    const char *call
);

/** Writes the full path of `node` (its prefixes joined) to `out`, for
    messages. `out` is always NUL-terminated. */
void pstrhttp__node_path(const pstrhttp_node_t *node, char *out, size_t size);

/* Paths (path.c) */

/** One piece of a parsed path pattern. */
enum pstrhttp__segment_kind {
    PSTRHTTP__SEG_STATIC,
    PSTRHTTP__SEG_PARAM, /** `:name` */
    PSTRHTTP__SEG_REST,  /** `*name` */
};

/** Steps through the segments of a pattern or a normalized path.
    `*rest` is the input left to read, a slice. Returns 1 and sets `seg`
    (a slice of the input) for each segment, 0 at the end. */
int pstrhttp__next_segment(pstring_t *rest, pstring_t *seg);

/** Checks one pattern segment and returns its kind, setting `name` to
    the parameter name (or the segment for static ones). Returns -1 if
    the segment is invalid, with a reason in `*why`. */
int pstrhttp__segment_parse(
    const pstring_t *seg, pstring_t *name, const char **why
);

/** Checks a prefix or route path given to a builder. Returns 0, or
    EINVAL with a reason in `*why`. `allowRest` allows a final `*name`. */
int pstrhttp__pattern_check(
    const char *pattern, size_t length, bool allowRest, const char **why
);

/** Normalizes the path of a request target into `out`, which must hold
    `length + 1` bytes: drops the query, percent-decodes, removes empty
    and `.` segments, resolves `..` and drops the trailing slash. The
    result starts with `/`, is NUL-terminated, and its length goes to
    `*outLength`.
    Errors: EINVAL (not origin-form, bad escape, NUL, encoded `/`, `..`
    above the root). */
int pstrhttp__path_normalize(
    char *out, size_t *outLength, const char *target, size_t length
);

/* Contexts (ctx.c) */

/** Prepares the context pool. Returns 0 or ENOMEM. */
int pstrhttp__pool_init(pstrhttp_t *srv);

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

/* Security (security.c) */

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

/* Files (file.c) */

/** Writes an IMF-fixdate (`Sun, 06 Nov 1994 08:49:37 GMT`). */
void pstrhttp__http_date(time_t t, char out[64]);

/* WebSockets (ws.c) */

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

/* Response (response.c) */

/** Returns the reason phrase of a status, "Unknown" if there is none. */
const char *pstrhttp__reason(int status);

/** Whether responses with `status` have a body to announce: not 1xx, 204
    and 304. HEAD responses announce the body of GET without sending it. */
static inline bool pstrhttp__status_has_body(int status) {
    return status >= 200 && status != 204 && status != 304;
}

/** Returns false if the response must not have a body: HEAD requests,
    1xx, 204 and 304. */
static inline bool pstrhttp__response_has_body(const pstrhttp_ctx_t *ctx) {
    return ctx->method != PSTRHTTP_HEAD
        && pstrhttp__status_has_body(ctx->status);
}

/** Empties the response body: the buffer, a file descriptor, which is
    closed, and a stream, which stops being the body. */
void pstrhttp__body_reset(pstrhttp_ctx_t *ctx);

/* Streams (stream.c), backend side. The consumer functions are called by
   the one thread sending the response. */

/** Results of `pstrhttp__stream_pull`. */
enum pstrhttp__pull {
    PSTRHTTP__PULL_DATA,   /** Bytes were copied */
    PSTRHTTP__PULL_WAIT,   /** Nothing yet: sleep, see below */
    PSTRHTTP__PULL_EOF,    /** `pstrhttp_stream_end` and all data sent */
    PSTRHTTP__PULL_CLOSED, /** Closed by shutdown: end with an error */
};

/** Copies up to `max` queued bytes into `buf`; `*n` gets the count. */
int pstrhttp__stream_pull(
    pstrhttp_stream_t *s, char *buf, size_t max, size_t *n
);

/** After PULL_WAIT, with the connection already parked: returns true if
    it stays parked until `backend->kick`, false if something arrived in
    the meantime (unpark it again and pull). */
bool pstrhttp__stream_sleep(pstrhttp_stream_t *s);

/** Closes the stream (shutdown): writes fail with EPIPE and pulls return
    PULL_CLOSED. Returns true if the consumer was asleep: the caller wakes
    it instead of a kick. Any thread; never calls user code. */
bool pstrhttp__stream_close(pstrhttp_stream_t *s);

/** The backend is done with the stream (from `pstrhttp__exchange_done`):
    tells the user if it was cut short, and drops the exchange's
    reference. */
void pstrhttp__stream_done(pstrhttp_stream_t *s);

/** Reads the file body into `resBody`, for backends without
    `PSTRHTTP__CAP_FD`. Returns 0 or an errno code (the descriptor is
    closed either way). */
int pstrhttp__fd_to_body(pstrhttp_ctx_t *ctx);

/** Responds with the file open as `fd` (taken, closed on failure):
    validators, conditional and range requests, the content type from
    `name`'s extension and the `PSTRHTTP_FILE_DOWNLOAD`/`IMMUTABLE`
    headers. Returns `PSTRHTTP_END` or a negative errno code (-EISDIR for
    directories). Used by `pstrhttp_send_file` and static trees. */
int pstrhttp__file_respond(
    pstrhttp_ctx_t *ctx, int fd, const char *name, unsigned flags
);

/** The handler of static file nodes (static.c). */
int pstrhttp__static_serve(pstrhttp_ctx_t *ctx);

/** Adds a response header without checking it. Returns 0 or ENOMEM. */
int pstrhttp__add_header(
    pstrhttp_ctx_t *ctx,
    const char *name,
    size_t nameLength,
    const char *value,
    size_t valueLength
);

/** Writes the names of the methods in `mask` to `out` (`GET, POST`). */
void pstrhttp__method_list(unsigned mask, char *out, size_t size);

/** Returns the method bit of a method name, PSTRHTTP_OTHER if unknown. */
unsigned pstrhttp__method_bit(const pstring_t *name);

/* Pipeline (pipeline.c) */

/** Records a failure with an errno code (status 500). */
void pstrhttp__fail_errno(pstrhttp_ctx_t *ctx, int errnum);

/** Replaces the response with the default rendering of the failure. */
void pstrhttp__render_error(pstrhttp_ctx_t *ctx);

/** Returns the timeout of the first `pstrhttp_stop`, the smallest if
    there were several, or `PSTRHTTP__NO_STOP`. */
static inline unsigned pstrhttp__stop_timeout(pstrhttp_t *srv) {
    return PF_ATOMIC_LOAD(&srv->stopTimeout);
}

/* Workers (worker.c) */

/** Starts `opt.workers` threads, if any. Returns 0 or an errno code. */
int pstrhttp__workers_start(pstrhttp_t *srv);

/** Closes the work channel and joins the workers. Contexts must not be
    offloaded anymore. */
void pstrhttp__workers_stop(pstrhttp_t *srv);

/** Runs the pipeline of an offloaded context on the calling worker until
    it suspends or needs its I/O thread back (body or response), then
    unparks it. */
void pstrhttp__worker_run(pstrhttp_ctx_t *ctx);

/* Router (router.c) */

/** Builds routes and the router from the tree. Called once after the
    initialization callback. Errors are recorded with `pstrhttp__fail`. */
int pstrhttp__compile(pstrhttp_t *srv);

/** Finds the route for a method bit and a normalized path. `params` must
    hold `srv->maxParams` slices; it receives slices of `path`.
    Returns 0 with `out->route` set, or ENOENT: `out->allowed` is 0 for
    404 and the accepted methods for 405. HEAD falls back to GET. */
int pstrhttp__router_match(
    const pstrhttp_t *srv,
    unsigned method,
    const pstring_t *path,
    pstring_t *params,
    struct pstrhttp__match *out
);

#endif /* PSTRHTTP_INTERNAL_H */
