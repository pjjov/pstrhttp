/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Trusted proxies: the client address and scheme from `Forwarded` or
    `X-Forwarded-*`, with `PSTRHTTP_OPT_TRUST_PROXY`.
*/

#include "core/ctx.h"
#include "middleware/middleware.h"
#include "proto/syntax.h"

#include <string.h>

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
    pstrhttp__trim(p, end);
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
        while (p < end && pf_isdigit(*p) && digits < 3) {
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
        else if (!pf_isxdigit(c) && c != '.')
            return false;
    }
    return colons >= 2;
}

static bool is_port(const char *p, const char *end) {
    if (p == end || end - p > 5)
        return false;
    for (; p < end; p++) {
        if (!pf_isdigit(*p))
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

/* Applies a scheme: https is secure, http isn't, others change nothing. */
static void apply_proto(pstrhttp_ctx_t *ctx, const char *p, const char *end) {
    if (pstrhttp__same(p, (size_t)(end - p), "https"))
        ctx->secure = true;
    else if (pstrhttp__same(p, (size_t)(end - p), "http"))
        ctx->secure = false;
}

static void apply_address(pstrhttp_ctx_t *ctx, const char *p, const char *end) {
    if (clean_address(&p, &end))
        ctx->remoteAddr = pstrhttp__slice(p, (size_t)(end - p));
}

/* Takes the next `;`-separated pair, skipping separators in quoted
   strings, and moves `*p` past it. */
static pstring_t next_pair(const char **p, const char *end) {
    const char *start = *p, *it = *p, *stop;
    bool quoted = false;

    for (; it < end && (quoted || *it != ';'); it++) {
        if (quoted && *it == '\\' && it + 1 < end)
            it++;
        else if (*it == '"')
            quoted = !quoted;
    }
    stop = it;
    *p = it < end ? it + 1 : end;
    return pstrhttp__slice(start, (size_t)(stop - start));
}

static void use_forwarded(pstrhttp_ctx_t *ctx, const pstring_t *header) {
    const char *p = pstrbuf(header), *end = p + pstrlen(header);

    last_item(&p, &end, ',');
    while (p < end) {
        pstring_t pair = next_pair(&p, end);
        const char *name = pstrbuf(&pair), *value, *nameEnd;
        const char *valueEnd = name + pstrlen(&pair);

        nameEnd = memchr(name, '=', pstrlen(&pair));
        if (!nameEnd)
            continue;
        value = nameEnd + 1;

        pstrhttp__trim(&name, &nameEnd);
        pstrhttp__trim(&value, &valueEnd);
        if (!unquote(&value, &valueEnd))
            continue;
        if (pstrhttp__same(name, (size_t)(nameEnd - name), "for"))
            apply_address(ctx, value, valueEnd);
        else if (pstrhttp__same(name, (size_t)(nameEnd - name), "proto"))
            apply_proto(ctx, value, valueEnd);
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
