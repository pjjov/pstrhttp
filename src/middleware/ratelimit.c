/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Rate limiting per client address.

    Generic cell rate algorithm: each address has a theoretical arrival
    time (TAT). A request at `now` is allowed if `max(TAT, now) - now`
    is at most `burst`, and then moves the TAT `interval` later. With
    `interval = window / requests` and `burst = window - interval`, that
    is `requests` at once, then one per `interval`.

    A client is an IPv4 address or the first 64 bits of an IPv6 one: a
    single computer can use all of the others.

    Clients live in shards, each a dict behind a mutex. A TAT in the
    past means a full allowance, the same as no entry, so such entries
    are dropped when a shard fills up; if that frees too little, the
    entries closest to a full allowance go as well (those whose remaining
    time is below the mean). Forgetting them costs the least: they could
    soon send a full burst anyway.

    The dicts hash with SipHash and a random key, so clients can't pick
    addresses that collide.
*/

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "middleware/middleware.h"

#include <cpolyfill/random.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/hash.h>
#include <stdio.h>
#include <string.h>

#define RL_SHARDS 16
#define RL_SHARD_MAX 4096

/* Who is counted, zero-padded so keys hash and compare as bytes: the bytes
   of an address, or what isn't one as text, cut if it's longer. */
typedef struct rl_client {
    unsigned char kind; /** `RL_IPV4`, `RL_IPV6` or `RL_TEXT` */
    unsigned char data[47];
} rl_client;

enum { RL_TEXT, RL_IPV4, RL_IPV6 };

typedef struct rl_shard {
    pf_mtx_t lock;
    dict(rl_client, uint64_t) tats;
} rl_shard;

struct rate_limit {
    allocator_t *allocator;
    uint64_t interval; /** ns between requests */
    uint64_t burst;    /** ns a TAT may be ahead of now */
    uint64_t key[2];   /** SipHash key */
    size_t shards;     /** Initialized shards, for cleanup */
    rl_shard shard[RL_SHARDS];
};

static uint64_t rl_siphash(const struct rate_limit *rl, const rl_client *c) {
    return iter_siphash(rl->key, c, sizeof(*c));
}

static iter_hash_t rl_hash(const void *key, void *user) {
    return (iter_hash_t)rl_siphash(user, key);
}

static int rl_eq(const void *a, const void *b, void *user) {
    (void)user;
    return memcmp(a, b, sizeof(rl_client)) == 0;
}

static void rate_limit_free(void *value) {
    struct rate_limit *rl = value;

    for (size_t i = 0; i < rl->shards; i++) {
        dictfree(rl->shard[i].tats);
        pf_mtx_destroy(&rl->shard[i].lock);
    }
    deallocate(rl->allocator, rl, sizeof(*rl));
}

static bool shard_init(struct rate_limit *rl, rl_shard *shard) {
    shard->tats = dictnew(rl_client, uint64_t, rl_hash, rl_eq, rl->allocator);
    if (!shard->tats)
        return false;
    if (pf_mtx_init(&shard->lock, pf_mtx_plain) != pf_thrd_success) {
        dictfree(shard->tats);
        return false;
    }
    dictcontext(shard->tats, rl);
    return true;
}

static struct rate_limit *rate_limit_new(
    allocator_t *allocator, unsigned requests, unsigned windowMs
) {
    struct rate_limit *rl = zallocate(allocator, sizeof(*rl));
    uint64_t window = (uint64_t)windowMs * 1000000u;

    if (!rl)
        return NULL;
    rl->allocator = allocator;
    rl->interval = window / requests ? window / requests : 1;
    rl->burst = window - rl->interval;
    rl->key[0] = pf_random_u64();
    rl->key[1] = pf_random_u64();

    for (; rl->shards < RL_SHARDS; rl->shards++) {
        if (!shard_init(rl, &rl->shard[rl->shards])) {
            rate_limit_free(rl);
            return NULL;
        }
    }
    return rl;
}

/* Makes room in a full shard, see above. */
static void rl_prune(rl_shard *shard, uint64_t now) {
    const rl_client *key;
    double sum = 0, mean;
    size_t kept = 0, before = dictcount(shard->tats);

    DICTFOREACH(shard->tats, key, tat) {
        if (*tat <= now) {
            dictremove(shard->tats, key, NULL, NULL);
        } else {
            sum += (double)(*tat - now);
            kept++;
        }
    }

    if (before - kept >= RL_SHARD_MAX / 8 || kept == 0)
        return;

    mean = sum / (double)kept;
    DICTFOREACH(shard->tats, key, tat) {
        if ((double)(*tat - now) <= mean)
            dictremove(shard->tats, key, NULL, NULL);
    }
}

static rl_client client_of(const char *address, size_t length) {
    /* IPv4 on a socket for both looks like `::ffff:192.0.2.1`. */
    static const unsigned char mapped[12] = { [10] = 0xff, [11] = 0xff };
    const char *zone = length ? memchr(address, '%', length) : NULL;
    size_t end = zone ? (size_t)(zone - address) : length;
    unsigned char bytes[16];
    char text[48];
    rl_client c;

    memset(&c, 0, sizeof(c));
    if (end < sizeof(text)) {
        if (end)
            memcpy(text, address, end);
        text[end] = '\0';
        if (pf_inet_pton(AF_INET, text, bytes) == 1) {
            c.kind = RL_IPV4;
            memcpy(c.data, bytes, 4);
            return c;
        }
        if (pf_inet_pton(AF_INET6, text, bytes) == 1) {
            bool v4 = memcmp(bytes, mapped, sizeof(mapped)) == 0;

            c.kind = v4 ? RL_IPV4 : RL_IPV6;
            memcpy(c.data, v4 ? bytes + 12 : bytes, v4 ? 4 : 8);
            return c;
        }
    }

    c.kind = RL_TEXT;
    if (length)
        memcpy(
            c.data, address, length < sizeof(c.data) ? length : sizeof(c.data)
        );
    return c;
}

/* BEFORE hook; the hook data is the `struct rate_limit`. */
static int rate_limit(pstrhttp_ctx_t *ctx) {
    struct rate_limit *rl = ctx->hookData;
    const pstring_t *remote = pstrhttp_remote_addr(ctx);
    uint64_t now = pf_time_ns(), *tat, start, wait = 0;
    rl_client client = client_of(pstrbuf(remote), pstrlen(remote));
    rl_shard *shard = &rl->shard[rl_siphash(rl, &client) >> 60];

    pf_mtx_lock(&shard->lock);
    tat = dictptr(shard->tats, &client);
    if (!tat) {
        if (dictcount(shard->tats) >= RL_SHARD_MAX)
            rl_prune(shard, now);
        tat = dictentry(shard->tats, &client, NULL);
    }
    if (tat) {
        start = *tat > now ? *tat : now;
        if (start - now > rl->burst)
            wait = start - now - rl->burst;
        else
            *tat = start + rl->interval;
    }
    pf_mtx_unlock(&shard->lock);

    if (!tat)
        return -ENOMEM;
    if (wait) {
        char seconds[24];

        snprintf(
            seconds,
            sizeof(seconds),
            "%llu",
            (unsigned long long)((wait + 999999999u) / 1000000000u)
        );
        if (pstrhttp_set_header(ctx, "Retry-After", seconds))
            return -ENOMEM;
        return pstrhttp_throw(ctx, 429, NULL);
    }
    return PSTRHTTP_NEXT;
}

size_t pstrhttp__rate_limit_count(const pstrhttp_node_t *node) {
    size_t count = 0;

    VECFOREACH(node->values, v) {
        struct rate_limit *rl = v->value;

        if (v->free != rate_limit_free)
            continue;
        for (size_t i = 0; i < RL_SHARDS; i++) {
            pf_mtx_lock(&rl->shard[i].lock);
            count += dictcount(rl->shard[i].tats);
            pf_mtx_unlock(&rl->shard[i].lock);
        }
    }
    return count;
}

PSTR_API int pstrhttp_use_rate_limit(
    pstrhttp_node_t *node, unsigned requests, unsigned windowMs
) {
    static const char call[] = "pstrhttp_use_rate_limit";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    pstrhttp_key_t *key;
    struct rate_limit *rl;
    int rc;

    if (!srv)
        return pstrhttp__sticky(node);
    if (requests == 0 || windowMs == 0)
        return pstrhttp__fail_at(
            node, EINVAL, call, "requests and windowMs must not be 0"
        );

    /* A key of its own, so the server frees the limiter with the node's
       values. */
    key = zallocate(pstrhttp__arena(srv), sizeof(*key));
    rl = key ? rate_limit_new(srv->allocator, requests, windowMs) : NULL;
    if (!rl)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    key->name = "rate limit";

    rc = pstrhttp_set(node, key, rl, rate_limit_free);
    if (rc)
        return rc;
    return pstrhttp__use(node, PSTRHTTP_PHASE_BEFORE, rate_limit, rl, call);
}
