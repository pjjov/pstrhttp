/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Contexts: the pool, the start and end of an exchange as the backends
    see it, per-request values, request IDs and logging. */

#include "backend.h"
#include "internal.h"
#include "multipart.h"

#include <cpolyfill/io.h>
#include <cpolyfill/stdc.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Pool                                                                     */
/* ------------------------------------------------------------------------ */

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

static pstrhttp_ctx_t *ctx_get(pstrhttp_t *srv) {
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

/* Every exchange ends here, so this is where deferred calls run. */
static void ctx_put(pstrhttp_ctx_t *ctx) {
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

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

int pstrhttp__ctx_strdup(
    pstrhttp_ctx_t *ctx, pstring_t *out, const char *str, size_t length
) {
    char *copy = allocate(pstrhttp__ctx_arena(ctx), length + 1);

    if (!copy)
        return ENOMEM;

    if (length)
        memcpy(copy, str, length);
    copy[length] = '\0';
    return pstrwrapb(out, copy, length, length) ? ENOMEM : 0;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

bool pstrhttp__casecmp(const pstring_t *a, const char *b, size_t length) {
    const char *buf = pstrbuf(a);

    if (pstrlen(a) != length)
        return false;
    for (size_t i = 0; i < length; i++) {
        if (lower(buf[i]) != lower(b[i]))
            return false;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* Exchange start                                                           */
/* ------------------------------------------------------------------------ */

static int copy_headers(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__request *req
) {
    allocator_t *arena = pstrhttp__ctx_arena(ctx);

    ctx->headers = vecnew(pstrhttp__header, arena);
    ctx->resHeaders = vecnew(pstrhttp__header, arena);
    if (!ctx->headers || !ctx->resHeaders
        || vecreserve(ctx->headers, req->headerCount))
        return ENOMEM;

    for (size_t i = 0; i < req->headerCount; i++) {
        const pstring_t *n = &req->headerNames[i], *v = &req->headerValues[i];
        pstrhttp__header h;

        if (pstrhttp__ctx_strdup(ctx, &h.name, pstrbuf(n), pstrlen(n))
            || pstrhttp__ctx_strdup(ctx, &h.value, pstrbuf(v), pstrlen(v))
            || vecpush(ctx->headers, &h, 1))
            return ENOMEM;
    }

    return 0;
}

static int route(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    size_t length = pstrlen(&ctx->target), outLength = 0;
    struct pstrhttp__match m;
    char *path;

    path = allocate(pstrhttp__ctx_arena(ctx), length + 1);
    if (!path)
        return ENOMEM;

    if (pstrhttp__path_normalize(
            path, &outLength, pstrbuf(&ctx->target), length
        )) {
        ctx->invalid = "Invalid request target";
        return 0;
    }
    pstrwrapb(&ctx->path, path, outLength, outLength);

    if (srv->maxParams) {
        ctx->params = allocate(
            pstrhttp__ctx_arena(ctx), srv->maxParams * sizeof(*ctx->params)
        );
        if (!ctx->params)
            return ENOMEM;
    }

    if (pstrhttp__router_match(srv, ctx->method, &ctx->path, ctx->params, &m)
        == 0) {
        ctx->route = m.route;
        ctx->paramCount = m.paramCount;
    } else {
        ctx->allowed = m.allowed;
    }
    return 0;
}

/* Strict `Content-Length`: digits only, repeated values must agree. */
static bool parse_length(const pstring_t *value, uint64_t *out) {
    const char *buf = pstrbuf(value);
    size_t length = pstrlen(value);

    if (length == 0)
        return false;
    for (size_t i = 0; i < length; i++) {
        if (buf[i] < '0' || buf[i] > '9')
            return false;
    }
    return pstrtouint64(out, value, NULL, 10) == 0;
}

static void detect_body(pstrhttp_ctx_t *ctx) {
    bool chunked = false;

    VECFOREACH(ctx->headers, h) {
        uint64_t length;

        if (pstrhttp__casecmp(&h->name, "Content-Length", 14)) {
            if (!parse_length(&h->value, &length)
                || (ctx->hasLength && length != ctx->contentLength)) {
                ctx->invalid = "Invalid Content-Length";
                break;
            }
            ctx->hasLength = true;
            ctx->contentLength = length;
        } else if (pstrhttp__casecmp(&h->name, "Transfer-Encoding", 17)) {
            chunked = true;
        }
    }

    if (chunked && ctx->hasLength && !ctx->invalid)
        ctx->invalid = "Both Content-Length and Transfer-Encoding";

    if (chunked || (ctx->hasLength && ctx->contentLength > 0))
        ctx->input = ctx->invalid ? PSTRHTTP__INPUT_DISCARD
                                  : PSTRHTTP__INPUT_WAITING;
}

static int begin(pstrhttp_ctx_t *ctx, const struct pstrhttp__request *req) {
    allocator_t *arena = pstrhttp__ctx_arena(ctx);
    const pstring_t *m = &req->method, *t = &req->target, *a = &req->remoteAddr;

    if (pstrhttp__ctx_strdup(ctx, &ctx->methodName, pstrbuf(m), pstrlen(m))
        || pstrhttp__ctx_strdup(ctx, &ctx->target, pstrbuf(t), pstrlen(t))
        || pstrhttp__ctx_strdup(ctx, &ctx->remoteAddr, pstrbuf(a), pstrlen(a))
        || copy_headers(ctx, req))
        return ENOMEM;

    if (pstralloc(&ctx->resBody, 64, arena) || pstralloc(&ctx->body, 16, arena))
        return ENOMEM;

    ctx->method = pstrhttp__method_bit(&ctx->methodName);
    ctx->secure = req->secure;
    if (ctx->srv->opt.flags & PSTRHTTP_OPT_TRUST_PROXY)
        pstrhttp__proxy_apply(ctx);

    if (route(ctx))
        return ENOMEM;
    if (!ctx->route->node && ctx->method == PSTRHTTP_OPTIONS)
        pstrhttp__cors_find(ctx);

    detect_body(ctx);
    return 0;
}

pstrhttp_ctx_t *pstrhttp__exchange_begin(
    pstrhttp_t *srv,
    const struct pstrhttp__backend *backend,
    void *conn,
    const struct pstrhttp__request *req
) {
    pstrhttp_ctx_t *ctx = ctx_get(srv);

    if (!ctx) {
        errno = ENOMEM;
        return NULL;
    }

    ctx->srv = srv;
    ctx->backend = backend;
    ctx->conn = conn;
    ctx->route = &srv->unmatched;
    ctx->status = 200;
    ctx->stage = PSTRHTTP__STAGE_BEFORE;
    ctx->depthLimit = SIZE_MAX;

    if (begin(ctx, req)) {
        ctx_put(ctx);
        errno = ENOMEM;
        return NULL;
    }

    return ctx;
}

/* ------------------------------------------------------------------------ */
/* Request body and exchange end                                            */
/* ------------------------------------------------------------------------ */

static int body_failed(pstrhttp_ctx_t *ctx, int error) {
    ctx->bodyError = error;
    ctx->input = PSTRHTTP__INPUT_DISCARD;
    return error;
}

int pstrhttp__exchange_body(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
) {
    const pstrhttp_node_t *node = ctx->route->node;
    int rc = 0;

    if (ctx->input != PSTRHTTP__INPUT_READING)
        return EINVAL;

    if (length == 0) {
        ctx->input = PSTRHTTP__INPUT_DONE;
        if (node->bodyMode == PSTRHTTP__BODY_STREAM)
            rc = ((pstrhttp_data_fn *)node->bodyFn)(ctx, NULL, 0);
        else if (node->bodyMode == PSTRHTTP__BODY_MULTIPART) {
            rc = pstrhttp__mp_finish(ctx->mp);
            if (!rc)
                rc = ((pstrhttp_part_fn *)node->bodyFn)(ctx, NULL, NULL, 0);
        }
        return rc ? body_failed(ctx, rc > 0 ? rc : EINVAL) : 0;
    }

    if (length > ctx->bodyLimit - ctx->received)
        return body_failed(ctx, EMSGSIZE);
    ctx->received += length;

    if (node->bodyMode == PSTRHTTP__BODY_STREAM)
        rc = ((pstrhttp_data_fn *)node->bodyFn)(ctx, data, length);
    else if (node->bodyMode == PSTRHTTP__BODY_MULTIPART)
        rc = pstrhttp__mp_feed(ctx->mp, data, length);
    else if (pstrcatb(&ctx->body, data, length))
        rc = ENOMEM;

    return rc ? body_failed(ctx, rc > 0 ? rc : EINVAL) : 0;
}

void pstrhttp__exchange_aborted(pstrhttp_ctx_t *ctx) {
    PF_ATOMIC_STORE(&ctx->aborted, 1);
}

void pstrhttp__exchange_done(pstrhttp_ctx_t *ctx) {
    ctx->stage = PSTRHTTP__STAGE_DONE;
    pstrhttp__ws_discard(ctx);
    if (ctx->stream)
        pstrhttp__stream_done(ctx->stream); /* Puts it with the last ref */
    else
        ctx_put(ctx);
}

void pstrhttp__orphan_add(pstrhttp_t *srv) {
    pf_mtx_lock(&srv->orphanLock);
    srv->orphans++;
    pf_mtx_unlock(&srv->orphanLock);
}

void pstrhttp__orphan_done(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;

    if (ctx->stream)
        pstrhttp__stream_done(ctx->stream);
    else
        ctx_put(ctx);

    pf_mtx_lock(&srv->orphanLock);
    if (--srv->orphans == 0)
        pf_cnd_broadcast(&srv->orphanCond);
    pf_mtx_unlock(&srv->orphanLock);
}

void pstrhttp__orphans_wait(pstrhttp_t *srv) {
    pf_mtx_lock(&srv->orphanLock);
    while (srv->orphans)
        pf_cnd_wait(&srv->orphanCond, &srv->orphanLock);
    pf_mtx_unlock(&srv->orphanLock);
}

/* ------------------------------------------------------------------------ */
/* Context accessors                                                        */
/* ------------------------------------------------------------------------ */

PSTR_API pstrhttp_t *pstrhttp_server(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->srv : NULL;
}

PSTR_API const pstrhttp_node_t *pstrhttp_route_of(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->route->node : NULL;
}

PSTR_API const char *pstrhttp_route_name(pstrhttp_ctx_t *ctx) {
    const pstrhttp_node_t *node = pstrhttp_route_of(ctx);

    /* Names are NUL-terminated copies, see pstrhttp__strdup. */
    return node && pstrlen(&node->name) ? pstrbuf(&node->name) : NULL;
}

PSTR_API allocator_t *pstrhttp_arena(pstrhttp_ctx_t *ctx) {
    return ctx ? pstrhttp__ctx_arena(ctx) : NULL;
}

PSTR_API int pstrhttp_aborted(pstrhttp_ctx_t *ctx) {
    return ctx && PF_ATOMIC_LOAD(&ctx->aborted);
}

PSTR_API void *pstrhttp_get(pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key) {
    pstrhttp__key k = key;
    void **value;

    if (!ctx || !key)
        return NULL;

    if (ctx->values) {
        VECFOREACH(ctx->values, it) {
            if (it->key == key)
                return it->value;
        }
    }

    value = dictptr(ctx->route->values, &k);
    return value ? *value : NULL;
}

PSTR_API int pstrhttp_ctx_set(
    pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key, void *value
) {
    pstrhttp__value entry = { key, value, NULL };

    if (!ctx || !key)
        return EINVAL;

    if (!ctx->values) {
        ctx->values = vecnew(pstrhttp__value, pstrhttp__ctx_arena(ctx));
        if (!ctx->values)
            return ENOMEM;
    }

    VECFOREACH(ctx->values, it) {
        if (it->key == key) {
            it->value = value;
            return 0;
        }
    }

    return vecpush(ctx->values, &entry, 1) ? ENOMEM : 0;
}

PSTR_API int pstrhttp_defer(
    pstrhttp_ctx_t *ctx, pstrhttp_free_fn *fn, void *value
) {
    struct pstrhttp__deferred *d;

    if (!fn)
        return EINVAL;

    /* Ownership passes to the server even when the call fails. */
    d = ctx ? allocate(pstrhttp__ctx_arena(ctx), sizeof(*d)) : NULL;
    if (!d) {
        fn(value);
        return ctx ? ENOMEM : EINVAL;
    }

    d->fn = fn;
    d->value = value;
    d->next = ctx->deferred;
    ctx->deferred = d;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Request IDs and logging                                                  */
/* ------------------------------------------------------------------------ */

#define REQUEST_ID_MAX 64

/* Accepts IDs of up to 64 characters from `[A-Za-z0-9._:-]`, which can't
   inject anything into logs or headers. */
static bool valid_request_id(const pstring_t *id) {
    const char *buf = pstrbuf(id);
    size_t length = pstrlen(id);

    if (length == 0 || length > REQUEST_ID_MAX)
        return false;

    for (size_t i = 0; i < length; i++) {
        char c = buf[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == ':'
              || c == '-'))
            return false;
    }
    return true;
}

/* splitmix64: spreads consecutive counters over the whole range. */
static uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

PSTR_API const pstring_t *pstrhttp_request_id(pstrhttp_ctx_t *ctx) {
    static const char hex[] = "0123456789abcdef";
    const pstring_t *header;
    char id[16];
    uint64_t n;

    if (!ctx)
        return NULL;
    if (pstrlen(&ctx->requestId))
        return &ctx->requestId;

    header = pstrhttp_header(ctx, "X-Request-Id", 0);
    if (header && valid_request_id(header)) {
        ctx->requestId = *header;
        return &ctx->requestId;
    }

    n = mix(ctx->srv->idBase + PF_ATOMIC_FETCH_ADD(&ctx->srv->idCounter, 1));
    for (int i = 15; i >= 0; i--, n >>= 4)
        id[i] = hex[n & 15];

    if (pstrhttp__ctx_strdup(ctx, &ctx->requestId, id, sizeof(id)))
        return NULL;
    return &ctx->requestId;
}

PSTR_API void pstrhttp_log(
    pstrhttp_ctx_t *ctx, int level, const char *format, ...
) {
    const pstring_t *id;
    char message[512];
    va_list ap;

    if (!ctx || !format || !ctx->srv->opt.log)
        return;

    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);

    id = pstrhttp_request_id(ctx);
    pstrhttp__log(
        ctx->srv,
        level,
        "[%.*s] %s",
        id ? (int)pstrlen(id) : 1,
        id ? pstrbuf(id) : "-",
        message
    );
}
