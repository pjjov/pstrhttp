/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Security middleware: constant-time comparison and security headers.

    Built-in hooks keep their settings in the hook data (`ctx->hookData`),
    copied into the server arena when the hook is added.
*/

#include "internal.h"

#include <errno.h>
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
