/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Security middleware: constant-time comparison, security headers,
    trusted proxies and rate limiting.

    Built-in hooks keep their settings in the hook data (`ctx->hookData`),
    copied into the server arena when the hook is added.
*/

#include "internal.h"

#include <cpolyfill/random.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Comparison                                                               */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_secure_equal(const pstring_t *a, const pstring_t *b) {
    const volatile unsigned char *x, *y;
    size_t la, lb;
    unsigned diff;

    if (!a || !b)
        return 0;

    x = (const volatile unsigned char *)pstrbuf(a);
    y = (const volatile unsigned char *)pstrbuf(b);
    la = pstrlen(a);
    lb = pstrlen(b);

    /* Walks all of `a` whatever `b` holds, so the time only depends on
       the lengths. Past the end of `b`, `a` is compared with itself. */
    diff = la != lb;
    for (size_t i = 0; i < la; i++) {
        unsigned char c = i < lb ? y[i] : x[i];
        diff |= x[i] ^ c;
    }
    return diff == 0;
}

/* ------------------------------------------------------------------------ */
/* Security headers                                                         */
/* ------------------------------------------------------------------------ */

static bool has_header(pstrhttp_ctx_t *ctx, const char *name) {
    size_t length = strlen(name);

    VECFOREACH(ctx->resHeaders, h) {
        if (pstrhttp__casecmp(&h->name, name, length))
            return true;
    }
    return false;
}

/* Adds a header unless the response already has one of that name, so
   handlers can override the defaults. */
static int set_default(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
) {
    if (has_header(ctx, name))
        return 0;
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

/* AFTER hook; the hook data is the CSP or NULL. */
static int security_headers(pstrhttp_ctx_t *ctx) {
    const char *csp = ctx->hookData;

    if (set_default(ctx, "X-Content-Type-Options", "nosniff")
        || set_default(
            ctx, "Referrer-Policy", "strict-origin-when-cross-origin"
        )
        || set_default(ctx, "X-Frame-Options", "SAMEORIGIN")
        || (pstrhttp_is_secure(ctx)
            && set_default(
                ctx, "Strict-Transport-Security", "max-age=31536000"
            ))
        || (csp && set_default(ctx, "Content-Security-Policy", csp)))
        return -ENOMEM;
    return PSTRHTTP_NEXT;
}

PSTR_API int pstrhttp_use_security_headers(
    pstrhttp_node_t *node, const char *csp
) {
    static const char call[] = "pstrhttp_use_security_headers";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    pstring_t copy = { 0 };

    if (!srv)
        return pstrhttp__sticky(node);

    if (csp) {
        size_t length = strlen(csp);

        if (pstrhttp__check_value(csp, length))
            return pstrhttp__fail_at(node, EINVAL, call, "invalid CSP");
        if (pstrhttp__strdup(srv, &copy, csp, length))
            return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }

    return pstrhttp__use(
        node,
        PSTRHTTP_PHASE_AFTER,
        security_headers,
        csp ? (void *)pstrbuf(&copy) : NULL,
        call
    );
}

/* ------------------------------------------------------------------------ */
/* Trusted proxies                                                          */
/* ------------------------------------------------------------------------ */

/*  With `PSTRHTTP_OPT_TRUST_PROXY`, the client address and scheme come
    from the last element of the last `Forwarded` header (RFC 7239), or
    without one from the last entries of `X-Forwarded-For` and
    `X-Forwarded-Proto`: those are the ones the nearest proxy added, the
    rest came from the client. Values that aren't IP addresses (`unknown`,
    obfuscated identifiers, garbage) leave the connection's address.
*/

static bool is_space(char c) { return c == ' ' || c == '\t'; }

static void trim(const char **p, const char **end) {
    while (*p < *end && is_space(**p))
        (*p)++;
    while (*end > *p && is_space((*end)[-1]))
        (*end)--;
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

/* Returns the last element of a list separated by `sep`, skipping
   separators in quoted strings. */
static void last_item(const char **p, const char **end, char sep) {
    const char *start = *p;
    bool quoted = false;

    for (const char *it = *p; it < *end; it++) {
        if (quoted && *it == '\\' && it + 1 < *end)
            it++;
        else if (*it == '"')
            quoted = !quoted;
        else if (!quoted && *it == sep)
            start = it + 1;
    }
    *p = start;
    trim(p, end);
}

/* Returns the last header named `name`, or NULL. */
static const pstring_t *last_header(pstrhttp_ctx_t *ctx, const char *name) {
    const pstring_t *found = NULL;
    size_t length = strlen(name);

    VECFOREACH(ctx->headers, h) {
        if (pstrhttp__casecmp(&h->name, name, length))
            found = &h->value;
    }
    return found;
}

static bool is_ipv4(const char *p, const char *end) {
    for (int part = 0; part < 4; part++) {
        unsigned value = 0;
        int digits = 0;

        if (part > 0 && (p == end || *p++ != '.'))
            return false;
        while (p < end && is_digit(*p) && digits < 3) {
            value = value * 10 + (unsigned)(*p++ - '0');
            digits++;
        }
        if (digits == 0 || value > 255)
            return false;
    }
    return p == end;
}

/* Characters and shape only: addresses come from a trusted proxy, this
   keeps out what isn't one. */
static bool is_ipv6(const char *p, const char *end) {
    size_t length = (size_t)(end - p), colons = 0;

    if (length < 2 || length > 45)
        return false;
    for (; p < end; p++) {
        char c = *p;

        if (c == ':')
            colons++;
        else if (
            !is_digit(c) && !(c >= 'a' && c <= 'f') && !(c >= 'A' && c <= 'F')
            && c != '.'
        )
            return false;
    }
    return colons >= 2;
}

static bool is_port(const char *p, const char *end) {
    if (p == end || end - p > 5)
        return false;
    for (; p < end; p++) {
        if (!is_digit(*p))
            return false;
    }
    return true;
}

/* Reduces `[v6]:port`, `[v6]`, `v4:port`, `v4` or `v6` to the address.
   Returns false if it isn't one. */
static bool clean_address(const char **p, const char **end) {
    const char *colon;

    if (*p < *end && **p == '[') {
        const char *close = memchr(*p, ']', (size_t)(*end - *p));

        if (!close
            || (close + 1 < *end
                && (close[1] != ':' || !is_port(close + 2, *end))))
            return false;
        (*p)++;
        *end = close;
        return is_ipv6(*p, *end);
    }

    colon = memchr(*p, ':', (size_t)(*end - *p));
    if (!colon)
        return is_ipv4(*p, *end);
    if (memchr(colon + 1, ':', (size_t)(*end - colon - 1)))
        return is_ipv6(*p, *end);

    /* One colon: IPv4 with a port. */
    if (!is_port(colon + 1, *end))
        return false;
    *end = colon;
    return is_ipv4(*p, *end);
}

/* Unquotes a parameter value of `Forwarded`. Quoted pairs are refused:
   no address or scheme needs them. */
static bool unquote(const char **p, const char **end) {
    if (*p == *end || **p != '"')
        return true;
    if (*end - *p < 2 || (*end)[-1] != '"')
        return false;
    (*p)++;
    (*end)--;
    return !memchr(*p, '\\', (size_t)(*end - *p));
}

static bool equals_ci(const char *p, const char *end, const char *word) {
    size_t length = strlen(word);
    pstring_t s;

    pstrwrapb(&s, (char *)p, (size_t)(end - p), (size_t)(end - p));
    return pstrhttp__casecmp(&s, word, length);
}

/* Applies a scheme: https is secure, http isn't, others change nothing. */
static void apply_proto(pstrhttp_ctx_t *ctx, const char *p, const char *end) {
    if (equals_ci(p, end, "https"))
        ctx->secure = true;
    else if (equals_ci(p, end, "http"))
        ctx->secure = false;
}

static void apply_address(pstrhttp_ctx_t *ctx, const char *p, const char *end) {
    if (clean_address(&p, &end))
        pstrwrapb(
            &ctx->remoteAddr, (char *)p, (size_t)(end - p), (size_t)(end - p)
        );
}

static void use_forwarded(pstrhttp_ctx_t *ctx, const pstring_t *header) {
    const char *p = pstrbuf(header), *end = p + pstrlen(header);

    last_item(&p, &end, ',');

    /* Pairs separated by `;`, outside quoted strings. */
    while (p < end) {
        const char *pair = p, *pairEnd, *eq;
        bool quoted = false;

        while (p < end && (quoted || *p != ';')) {
            if (quoted && *p == '\\' && p + 1 < end)
                p++;
            else if (*p == '"')
                quoted = !quoted;
            p++;
        }
        pairEnd = p;
        if (p < end)
            p++;

        trim(&pair, &pairEnd);
        eq = memchr(pair, '=', (size_t)(pairEnd - pair));
        if (!eq)
            continue;

        {
            const char *name = pair, *nameEnd = eq;
            const char *value = eq + 1, *valueEnd = pairEnd;

            trim(&name, &nameEnd);
            trim(&value, &valueEnd);
            if (!unquote(&value, &valueEnd))
                continue;
            if (equals_ci(name, nameEnd, "for"))
                apply_address(ctx, value, valueEnd);
            else if (equals_ci(name, nameEnd, "proto"))
                apply_proto(ctx, value, valueEnd);
        }
    }
}

void pstrhttp__proxy_apply(pstrhttp_ctx_t *ctx) {
    const pstring_t *h = last_header(ctx, "Forwarded");
    const char *p, *end;

    if (h) {
        use_forwarded(ctx, h);
        return;
    }

    if ((h = last_header(ctx, "X-Forwarded-For"))) {
        p = pstrbuf(h);
        end = p + pstrlen(h);
        last_item(&p, &end, ',');
        apply_address(ctx, p, end);
    }

    if ((h = last_header(ctx, "X-Forwarded-Proto"))) {
        p = pstrbuf(h);
        end = p + pstrlen(h);
        last_item(&p, &end, ',');
        apply_proto(ctx, p, end);
    }
}

/* ------------------------------------------------------------------------ */
/* Rate limiting                                                            */
/* ------------------------------------------------------------------------ */

/*  Generic cell rate algorithm: each address has a theoretical arrival
    time (TAT). A request at `now` is allowed if `max(TAT, now) - now`
    is at most `burst`, and then moves the TAT `interval` later. With
    `interval = window / requests` and `burst = window - interval`, that
    is `requests` at once, then one per `interval`.

    Addresses live in shards, each a dict behind a mutex. A TAT in the
    past means a full allowance, the same as no entry, so such entries
    are dropped when a shard fills up; if that frees too little, the
    entries closest to a full allowance go as well (those whose remaining
    time is below the mean). Forgetting them costs the least: they could
    soon send a full burst anyway.

    The dicts hash with SipHash and a random key, so clients can't pick
    addresses that collide.
*/

#define RL_SHARDS 16
#define RL_SHARD_MAX 4096

/* Address text, zero-padded so keys hash and compare as bytes. Longer
   addresses (none are valid IPs) are cut. */
typedef struct rl_addr {
    unsigned char length;
    char text[47];
} rl_addr;

typedef struct rl_shard {
    pf_mtx_t lock;
    dict(rl_addr, uint64_t) tats;
} rl_shard;

struct rate_limit {
    allocator_t *allocator;
    uint64_t interval; /** ns between requests */
    uint64_t burst;    /** ns a TAT may be ahead of now */
    uint64_t key[2];   /** SipHash key */
    size_t shards;     /** Initialized shards, for cleanup */
    rl_shard shard[RL_SHARDS];
};

#define ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))

static void sipround(uint64_t v[4]) {
    v[0] += v[1];
    v[1] = ROTL(v[1], 13) ^ v[0];
    v[0] = ROTL(v[0], 32);
    v[2] += v[3];
    v[3] = ROTL(v[3], 16) ^ v[2];
    v[0] += v[3];
    v[3] = ROTL(v[3], 21) ^ v[0];
    v[2] += v[1];
    v[1] = ROTL(v[1], 17) ^ v[2];
    v[2] = ROTL(v[2], 32);
}

static uint64_t load64(const unsigned char *p) {
    uint64_t x = 0;

    for (int i = 7; i >= 0; i--)
        x = (x << 8) | p[i];
    return x;
}

uint64_t pstrhttp__siphash(
    const uint64_t key[2], const void *data, size_t length
) {
    const unsigned char *in = data;
    uint64_t v[4] = {
        key[0] ^ 0x736f6d6570736575ull,
        key[1] ^ 0x646f72616e646f6dull,
        key[0] ^ 0x6c7967656e657261ull,
        key[1] ^ 0x7465646279746573ull,
    };
    uint64_t m;

    /* A multiple of 8, so the last block only holds the length. */
    for (size_t i = 0; i + 8 <= length; i += 8) {
        m = load64(in + i);
        v[3] ^= m;
        sipround(v);
        v[0] ^= m;
    }
    m = (uint64_t)length << 56;
    v[3] ^= m;
    sipround(v);
    v[0] ^= m;

    v[2] ^= 0xff;
    sipround(v);
    sipround(v);
    sipround(v);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

static uint64_t rl_siphash(const struct rate_limit *rl, const rl_addr *a) {
    return pstrhttp__siphash(rl->key, a, sizeof(*a));
}

static iter_hash_t rl_hash(const void *key, void *user) {
    return (iter_hash_t)rl_siphash(user, key);
}

static int rl_eq(const void *a, const void *b, void *user) {
    (void)user;
    return memcmp(a, b, sizeof(rl_addr)) == 0;
}

static void rate_limit_free(void *value) {
    struct rate_limit *rl = value;

    for (size_t i = 0; i < rl->shards; i++) {
        dictfree(rl->shard[i].tats);
        pf_mtx_destroy(&rl->shard[i].lock);
    }
    deallocate(rl->allocator, rl, sizeof(*rl));
}

/* Makes room in a full shard, see above. */
static void rl_prune(rl_shard *shard, uint64_t now) {
    const rl_addr *key;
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

/* BEFORE hook; the hook data is the `struct rate_limit`. */
static int rate_limit(pstrhttp_ctx_t *ctx) {
    struct rate_limit *rl = ctx->hookData;
    const pstring_t *remote = pstrhttp_remote_addr(ctx);
    uint64_t now = pf_time_ns(), *tat, start, wait = 0;
    rl_addr addr;
    rl_shard *shard;

    memset(&addr, 0, sizeof(addr));
    addr.length = (unsigned char)(pstrlen(remote) < sizeof(addr.text)
                                      ? pstrlen(remote)
                                      : sizeof(addr.text));
    memcpy(addr.text, pstrbuf(remote), addr.length);
    shard = &rl->shard[rl_siphash(rl, &addr) >> 60];

    pf_mtx_lock(&shard->lock);
    tat = dictptr(shard->tats, &addr);
    if (!tat) {
        if (dictcount(shard->tats) >= RL_SHARD_MAX)
            rl_prune(shard, now);
        tat = dictentry(shard->tats, &addr, NULL);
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
    uint64_t window;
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
    rl = zallocate(srv->allocator, sizeof(*rl));
    if (!key || !rl) {
        if (rl)
            deallocate(srv->allocator, rl, sizeof(*rl));
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }
    key->name = "rate limit";

    window = (uint64_t)windowMs * 1000000u;
    rl->allocator = srv->allocator;
    rl->interval = window / requests ? window / requests : 1;
    rl->burst = window - rl->interval;
    rl->key[0] = pf_random_u64();
    rl->key[1] = pf_random_u64();

    for (; rl->shards < RL_SHARDS; rl->shards++) {
        rl_shard *shard = &rl->shard[rl->shards];

        shard->tats = dictnew(rl_addr, uint64_t, rl_hash, rl_eq, rl->allocator);
        if (!shard->tats)
            break;
        if (pf_mtx_init(&shard->lock, pf_mtx_plain) != pf_thrd_success) {
            dictfree(shard->tats);
            break;
        }
        dictcontext(shard->tats, rl);
    }
    if (rl->shards < RL_SHARDS) {
        rate_limit_free(rl);
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }

    rc = pstrhttp_set(node, key, rl, rate_limit_free);
    if (rc)
        return rc;
    return pstrhttp__use(node, PSTRHTTP_PHASE_BEFORE, rate_limit, rl, call);
}

/* ------------------------------------------------------------------------ */
/* CORS                                                                     */
/* ------------------------------------------------------------------------ */

/*  The settings are a keyed value, so the nearest `pstrhttp_use_cors`
    wins and its hook runs once per request (`ctx->corsDone`).

    Preflights (OPTIONS with `Origin` and `Access-Control-Request-Method`)
    rarely have a route of their own. When no route takes OPTIONS,
    exchange begin finds the route the preflight asks about
    (`pstrhttp__cors_find`) and the root pipeline answers it with that
    route's settings instead of 405, so the guards of its groups don't
    see a request that carries no credentials. A route that does take
    OPTIONS gets the preflight answered by the hook.
*/

PSTRHTTP_KEY(static, CORS_KEY, "cors");

struct pstrhttp__cors {
    pstring_t *origins;
    size_t originCount;
    bool anyOrigin;
    bool credentials;
    unsigned methods;
    const char *headers;       /** Or NULL */
    const char *exposeHeaders; /** Or NULL */
    unsigned maxAge;
};

static const struct pstrhttp__cors *cors_of(const struct pstrhttp__route *r) {
    pstrhttp__key key = &CORS_KEY;
    void **value = dictptr(r->values, &key);

    return value ? *value : NULL;
}

static bool is_preflight(pstrhttp_ctx_t *ctx) {
    return ctx->method == PSTRHTTP_OPTIONS && pstrhttp_header(ctx, "Origin", 0)
        && pstrhttp_header(ctx, "Access-Control-Request-Method", 0);
}

static bool origin_allowed(
    const struct pstrhttp__cors *c, const pstring_t *origin
) {
    if (c->anyOrigin)
        return true;
    for (size_t i = 0; i < c->originCount; i++) {
        if (pstrhttp__casecmp(
                origin, pstrbuf(&c->origins[i]), pstrlen(&c->origins[i])
            ))
            return true;
    }
    return false;
}

static int add(pstrhttp_ctx_t *ctx, const char *name, const char *value) {
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

/* Headers shared by preflights and actual requests. Returns 0, or an
   errno code. */
static int allow_origin(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__cors *c, const pstring_t *origin
) {
    int rc;

    if (c->anyOrigin)
        return add(ctx, "Access-Control-Allow-Origin", "*");

    rc = pstrhttp__add_header(
        ctx, "Access-Control-Allow-Origin", 27, pstrbuf(origin), pstrlen(origin)
    );
    if (!rc && c->credentials)
        rc = add(ctx, "Access-Control-Allow-Credentials", "true");
    return rc;
}

/* Answers a preflight: 204, with the CORS headers if the origin may. */
static int preflight(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__cors *c, unsigned allowed
) {
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    char methods[128];
    int rc;

    rc = add(
        ctx,
        "Vary",
        "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"
    );
    if (!rc && origin_allowed(c, origin)) {
        pstrhttp__method_list(
            c->methods ? c->methods : allowed, methods, sizeof(methods)
        );
        rc = allow_origin(ctx, c, origin);
        if (!rc)
            rc = add(ctx, "Access-Control-Allow-Methods", methods);
        if (!rc && c->headers)
            rc = add(ctx, "Access-Control-Allow-Headers", c->headers);
        if (!rc && c->maxAge) {
            char age[16];

            snprintf(age, sizeof(age), "%u", c->maxAge);
            rc = add(ctx, "Access-Control-Max-Age", age);
        }
    }
    if (rc)
        return -rc;

    pstrhttp__body_reset(ctx);
    ctx->status = 204;
    return PSTRHTTP_END;
}

void pstrhttp__cors_find(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    const pstring_t *asked;
    struct pstrhttp__match m;
    unsigned method;

    if (!is_preflight(ctx) || !ctx->allowed)
        return;

    /* The asked method, or any the path takes: an unknown method still
       gets the list to refuse it with. */
    asked = pstrhttp_header(ctx, "Access-Control-Request-Method", 0);
    method = pstrhttp__method_bit(asked) & ctx->allowed;
    if (!method)
        method = ctx->allowed & (~ctx->allowed + 1);

    if (pstrhttp__router_match(srv, method, &ctx->path, ctx->params, &m) == 0)
        ctx->preflight = cors_of(m.route);
}

int pstrhttp__cors_preflight(pstrhttp_ctx_t *ctx) {
    return preflight(ctx, ctx->preflight, ctx->allowed);
}

/* Methods of every route at the request path. */
static int path_methods(pstrhttp_ctx_t *ctx, unsigned *out) {
    pstrhttp_t *srv = ctx->srv;
    struct pstrhttp__match m;
    pstring_t *params = NULL;

    if (srv->maxParams) {
        params = allocate(
            pstrhttp__ctx_arena(ctx), srv->maxParams * sizeof(*params)
        );
        if (!params)
            return ENOMEM;
    }
    pstrhttp__router_match(srv, 0, &ctx->path, params, &m);
    *out = m.allowed;
    return 0;
}

/* BEFORE hook. */
static int cors(pstrhttp_ctx_t *ctx) {
    const struct pstrhttp__cors *c = cors_of(ctx->route);
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    unsigned allowed;
    int rc;

    if (ctx->corsDone || !c || !origin)
        return PSTRHTTP_NEXT;
    ctx->corsDone = true;

    if (is_preflight(ctx)) {
        /* Without a route the root pipeline answers it, or it is 404. */
        if (!ctx->route->node)
            return PSTRHTTP_NEXT;
        rc = path_methods(ctx, &allowed);
        return rc ? -rc : preflight(ctx, c, allowed);
    }

    rc = c->anyOrigin ? 0 : add(ctx, "Vary", "Origin");
    if (!rc && origin_allowed(c, origin)) {
        rc = allow_origin(ctx, c, origin);
        if (!rc && c->exposeHeaders)
            rc = add(ctx, "Access-Control-Expose-Headers", c->exposeHeaders);
    }
    return rc ? -rc : PSTRHTTP_NEXT;
}

/* Copies an optional header value into the server arena. */
static int copy_value(
    pstrhttp_node_t *node, const char *call, const char *in, const char **out
) {
    pstring_t copy;
    size_t length;

    *out = NULL;
    if (!in)
        return 0;

    length = strlen(in);
    if (length == 0 || pstrhttp__check_value(in, length))
        return pstrhttp__fail_at(node, EINVAL, call, "invalid header value");
    if (pstrhttp__strdup(node->srv, &copy, in, length))
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    *out = pstrbuf(&copy);
    return 0;
}

PSTR_API int pstrhttp_use_cors(
    pstrhttp_node_t *node, const struct pstrhttp_cors *options
) {
    static const char call[] = "pstrhttp_use_cors";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    struct pstrhttp__cors *c;
    size_t count = 0;
    int rc;

    if (!srv)
        return pstrhttp__sticky(node);
    if (!options || !options->origins || !options->origins[0])
        return pstrhttp__fail_at(node, EINVAL, call, "no origins");

    while (options->origins[count])
        count++;

    c = zallocate(pstrhttp__arena(srv), sizeof(*c));
    if (c)
        c->origins = allocate(pstrhttp__arena(srv), count * sizeof(pstring_t));
    if (!c || !c->origins)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");

    for (size_t i = 0; i < count; i++) {
        const char *o = options->origins[i];
        size_t length = strlen(o);

        if (length == 0 || pstrhttp__check_value(o, length))
            return pstrhttp__fail_at(node, EINVAL, call, "invalid origin");
        if (strcmp(o, "*") == 0) {
            c->anyOrigin = true;
            continue;
        }
        if (pstrhttp__strdup(srv, &c->origins[c->originCount++], o, length))
            return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }

    c->credentials = options->credentials != 0;
    if (c->anyOrigin && c->credentials)
        return pstrhttp__fail_at(
            node, EINVAL, call, "credentials can't be allowed for \"*\""
        );

    c->methods = options->methods;
    c->maxAge = options->maxAge;
    if ((rc = copy_value(node, call, options->headers, &c->headers))
        || (rc = copy_value(
                node, call, options->exposeHeaders, &c->exposeHeaders
            )))
        return rc;

    rc = pstrhttp_set(node, &CORS_KEY, c, NULL);
    if (rc)
        return rc;
    return pstrhttp__use(node, PSTRHTTP_PHASE_BEFORE, cors, NULL, call);
}
