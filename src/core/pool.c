/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The pool of contexts, which keeps their arenas warm.
*/

#include "core/ctx.h"
#include "core/server.h"

#include <cpolyfill/io.h>
#include <cpolyfill/stdc.h>
#include <errno.h>
#include <string.h>

static size_t arena_size(const arena_allocator_t *arena) {
    size_t total = 0;

    for (const struct arena_block *b = arena->block; b; b = b->next)
        total += b->allocated;
    return total;
}

static void ctx_destroy(pstrhttp_t *srv, pstrhttp_ctx_t *ctx) {
    arena_allocator_free(&ctx->arena);
    pstrhttp__free(srv, ctx, sizeof(*ctx));
}

/* The pool is split into shards, and every thread sticks to one, so I/O
   threads rarely wait for each other. Contexts are all alike: one goes back
   to the shard of the thread that releases it, wherever it came from. */
static union pstrhttp__pool *pool_shard(pstrhttp_t *srv) {
    static PF_ATOMIC(unsigned) threads;
    static PF_THREAD_LOCAL unsigned mine; /* Plus one, 0 until known */

    if (!mine)
        mine = PF_ATOMIC_FETCH_ADD(&threads, 1) % PSTRHTTP__POOL_SHARDS + 1;
    return &srv->pool[mine - 1];
}

int pstrhttp__pool_init(pstrhttp_t *srv) {
    for (; srv->poolShards < PSTRHTTP__POOL_SHARDS; srv->poolShards++) {
        if (pf_mtx_init(&srv->pool[srv->poolShards].s.lock, pf_mtx_plain)
            != pf_thrd_success)
            return ENOMEM;
    }
    return 0;
}

pstrhttp_ctx_t *pstrhttp__ctx_get(pstrhttp_t *srv) {
    union pstrhttp__pool *pool = pool_shard(srv);
    pstrhttp_ctx_t *ctx;

    pf_mtx_lock(&pool->s.lock);
    ctx = pool->s.first;
    if (ctx) {
        pool->s.first = ctx->nextFree;
        pool->s.size--;
    }
    pf_mtx_unlock(&pool->s.lock);

    if (!ctx) {
        ctx = pstrhttp__alloc(srv, sizeof(*ctx));
        if (!ctx)
            return NULL;
        arena_allocator_init(&ctx->arena, srv->allocator);
    } else {
        /* Everything but the arena starts zeroed again. */
        arena_allocator_t arena = ctx->arena;
        memset(ctx, 0, sizeof(*ctx));
        memcpy(&ctx->arena, &arena, sizeof(arena));
    }

    ctx->resFd = -1;
    PF_ATOMIC_STORE(&ctx->suspend, PSTRHTTP__SUSP_NONE);
    PF_ATOMIC_STORE(&ctx->aborted, 0);
    return ctx;
}

void pstrhttp__ctx_put(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    union pstrhttp__pool *pool = pool_shard(srv);

    /* First, as Windows can't remove files that are open. */
    if (ctx->resFd >= 0)
        pf_close(ctx->resFd);

    /* Unlinked before the call, which may defer more. */
    while (ctx->deferred) {
        struct pstrhttp__deferred *d = ctx->deferred;
        ctx->deferred = d->next;
        d->fn(d->value);
    }

    /* Arena strings: these only forget their buffers. */
    pstrfree(&ctx->body);
    pstrfree(&ctx->resBody);

    if (arena_size(&ctx->arena) > PSTRHTTP__POOL_ARENA_MAX) {
        arena_allocator_free(&ctx->arena);
        arena_allocator_init(&ctx->arena, srv->allocator);
    } else {
        deallocate_all(pstrhttp__ctx_arena(ctx));
    }

    pf_mtx_lock(&pool->s.lock);
    if (pool->s.size < PSTRHTTP__POOL_MAX) {
        ctx->nextFree = pool->s.first;
        pool->s.first = ctx;
        pool->s.size++;
        ctx = NULL;
    }
    pf_mtx_unlock(&pool->s.lock);

    if (ctx)
        ctx_destroy(srv, ctx);
}

void pstrhttp__pool_free(pstrhttp_t *srv) {
    while (srv->poolShards) {
        union pstrhttp__pool *pool = &srv->pool[--srv->poolShards];
        pstrhttp_ctx_t *ctx = pool->s.first, *next;

        for (; ctx; ctx = next) {
            next = ctx->nextFree;
            ctx_destroy(srv, ctx);
        }
        pf_mtx_destroy(&pool->s.lock);
    }
}
