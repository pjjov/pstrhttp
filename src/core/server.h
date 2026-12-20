/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The server object and its helpers: memory, log, sticky errors,
    construction. */

#ifndef PSTRHTTP_SERVER_H
#define PSTRHTTP_SERVER_H

#include "core/router.h"
#include "core/tree.h"
#include "proto/syntax.h"

#include <allocator.h>
#include <allocator_arena.h>
#include <cpolyfill/atomic.h>
#include <cpolyfill/threads.h>
#include <iter/channel.h>
#include <limits.h>

struct pstrhttp__backend;
struct pstrhttp__wsloop;

/** `srv->stopTimeout` before `pstrhttp_stop`. */
#define PSTRHTTP__NO_STOP UINT_MAX

/** Default limit of buffered request bodies. */
#define PSTRHTTP__DEFAULT_MAX_BODY ((size_t)1 << 20)

/** Idle contexts kept for reuse in each shard of the pool, and the arena
    size above which a context's arena is released instead of kept. */
#define PSTRHTTP__POOL_SHARDS 8
#define PSTRHTTP__POOL_MAX 64
#define PSTRHTTP__POOL_ARENA_MAX ((size_t)64 << 10)

/** Lifecycle of a server. */
enum pstrhttp__state {
    PSTRHTTP__INIT,    /** Inside `pstrhttp_open`: the tree may change */
    PSTRHTTP__READY,   /** Open, not serving */
    PSTRHTTP__RUNNING, /** Inside `run`, or after `start` */
    PSTRHTTP__STOPPED,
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

    /** Idle contexts, see pool.c. */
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

/** Returns the timeout of the first `pstrhttp_stop`, the smallest if
    there were several, or `PSTRHTTP__NO_STOP`. */
static inline unsigned pstrhttp__stop_timeout(pstrhttp_t *srv) {
    return PF_ATOMIC_LOAD(&srv->stopTimeout);
}

#endif /* PSTRHTTP_SERVER_H */
