/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Request accessors. The query string and cookies are parsed on first
    use into the context arena; both parsers skip malformed pairs instead
    of failing the request. */

#include "internal.h"

#include <errno.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Methods                                                                  */
/* ------------------------------------------------------------------------ */

static const struct {
    const char *name;
    size_t length;
    unsigned bit;
} methods[] = {
    { "GET", 3, PSTRHTTP_GET },         { "HEAD", 4, PSTRHTTP_HEAD },
    { "POST", 4, PSTRHTTP_POST },       { "PUT", 3, PSTRHTTP_PUT },
    { "DELETE", 6, PSTRHTTP_DELETE },   { "PATCH", 5, PSTRHTTP_PATCH },
    { "OPTIONS", 7, PSTRHTTP_OPTIONS }, { "CONNECT", 7, PSTRHTTP_CONNECT },
    { "TRACE", 5, PSTRHTTP_TRACE },
};

#define METHOD_COUNT (sizeof(methods) / sizeof(methods[0]))

/* Method names are case-sensitive (RFC 9110, 9.1). */
unsigned pstrhttp__method_bit(const pstring_t *name) {
    for (size_t i = 0; i < METHOD_COUNT; i++) {
        if (pstrequalb(name, methods[i].name, methods[i].length)
            == PSTRING_TRUE)
            return methods[i].bit;
    }
    return PSTRHTTP_OTHER;
}

void pstrhttp__method_list(unsigned mask, char *out, size_t size) {
    size_t w = 0;

    if (size == 0)
        return;

    for (size_t i = 0; i < METHOD_COUNT; i++) {
        size_t need = methods[i].length + (w ? 2 : 0);

        if (!(mask & methods[i].bit) || w + need >= size)
            continue;
        if (w) {
            out[w++] = ',';
            out[w++] = ' ';
        }
        memcpy(out + w, methods[i].name, methods[i].length);
        w += methods[i].length;
    }
    out[w] = '\0';
}

PSTR_API unsigned pstrhttp_method(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->method : 0;
}

PSTR_API const pstring_t *pstrhttp_method_name(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->methodName : NULL;
}

/* ------------------------------------------------------------------------ */
/* Request line and connection                                              */
/* ------------------------------------------------------------------------ */

PSTR_API const pstring_t *pstrhttp_url(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->target : NULL;
}

PSTR_API const pstring_t *pstrhttp_path(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->path : NULL;
}

PSTR_API const pstring_t *pstrhttp_remote_addr(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->remoteAddr : NULL;
}

PSTR_API int pstrhttp_is_secure(pstrhttp_ctx_t *ctx) {
    return ctx && ctx->secure;
}

PSTR_API const pstring_t *pstrhttp_body(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->body : NULL;
}

/* ------------------------------------------------------------------------ */
/* Path parameters                                                          */
/* ------------------------------------------------------------------------ */

PSTR_API const pstring_t *pstrhttp_param(
    pstrhttp_ctx_t *ctx, const char *name
) {
    size_t length;

    if (!ctx || !name || !ctx->route->params)
        return NULL;

    length = strlen(name);
    VECENUMERATE(ctx->route->params, i, it) {
        if (i >= ctx->paramCount)
            break;
        if (pstrequalb(it, name, length) == PSTRING_TRUE)
            return &ctx->params[i];
    }
    return NULL;
}

PSTR_API int pstrhttp_param_int(
    pstrhttp_ctx_t *ctx, const char *name, int64_t *out
) {
    const pstring_t *value = pstrhttp_param(ctx, name);
    int64_t n;
    int rc;

    if (!value)
        return ENOENT;
    if (!out)
        return EINVAL;

    rc = pstrtoint64(&n, value, NULL, 10);
    if (rc == PSTRING_ERANGE)
        return ERANGE;
    if (rc)
        return EINVAL;

    *out = n;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Headers                                                                  */
/* ------------------------------------------------------------------------ */

PSTR_API const pstring_t *pstrhttp_header(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
) {
    size_t length;

    if (!ctx || !name)
        return NULL;

    length = strlen(name);
    VECFOREACH(ctx->headers, it) {
        if (pstrhttp__casecmp(&it->name, name, length) && index-- == 0)
            return &it->value;
    }
    return NULL;
}

PSTR_API int pstrhttp_header_each(
    pstrhttp_ctx_t *ctx,
    int (*fn)(const pstring_t *name, const pstring_t *value, void *user),
    void *user
) {
    if (!ctx || !fn)
        return EINVAL;

    VECFOREACH(ctx->headers, it) {
        int rc = fn(&it->name, &it->value, user);
        if (rc)
            return rc;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Query string                                                             */
/* ------------------------------------------------------------------------ */

static int hexval(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Decodes `application/x-www-form-urlencoded` text into the arena.
   Returns 0, ENOMEM, or EINVAL for a bad escape or an encoded NUL. */
static int form_decode(
    pstrhttp_ctx_t *ctx, pstring_t *out, const char *in, size_t length
) {
    char *buf = allocate(pstrhttp__ctx_arena(ctx), length + 1);
    size_t w = 0;

    if (!buf)
        return ENOMEM;

    for (size_t i = 0; i < length; i++) {
        char c = in[i];

        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            int hi, lo;

            if (length - i < 3 || (hi = hexval(in[i + 1])) < 0
                || (lo = hexval(in[i + 2])) < 0 || (hi == 0 && lo == 0))
                return EINVAL;
            c = (char)(hi << 4 | lo);
            i += 2;
        }
        buf[w++] = c;
    }

    buf[w] = '\0';
    return pstrwrapb(out, buf, w, w) ? ENOMEM : 0;
}

static int parse_query(pstrhttp_ctx_t *ctx) {
    const char *start = pstrbuf(&ctx->target);
    const char *end = start + pstrlen(&ctx->target);
    const char *p, *hash;

    ctx->query = vecnew(pstrhttp__header, pstrhttp__ctx_arena(ctx));
    if (!ctx->query)
        return ENOMEM;

    p = memchr(start, '?', (size_t)(end - start));
    if (!p)
        return 0;
    p++;
    hash = memchr(p, '#', (size_t)(end - p));
    if (hash)
        end = hash;

    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *stop = amp ? amp : end;
        const char *eq = memchr(p, '=', (size_t)(stop - p));
        const char *nameEnd = eq ? eq : stop;
        pstrhttp__header pair = { 0 };
        int rc = 0;

        if (nameEnd > p) {
            rc = form_decode(ctx, &pair.name, p, (size_t)(nameEnd - p));
            if (!rc && eq)
                rc = form_decode(
                    ctx, &pair.value, eq + 1, (size_t)(stop - eq - 1)
                );
            if (rc == ENOMEM)
                return ENOMEM;
            if (!rc && vecpush(ctx->query, &pair, 1))
                return ENOMEM;
        }

        p = stop < end ? stop + 1 : end;
    }

    return 0;
}

PSTR_API const pstring_t *pstrhttp_query(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
) {
    size_t length;

    if (!ctx || !name)
        return NULL;
    if (!ctx->query && parse_query(ctx)) {
        ctx->query = NULL;
        return NULL;
    }

    length = strlen(name);
    VECFOREACH(ctx->query, it) {
        if (pstrequalb(&it->name, name, length) == PSTRING_TRUE && index-- == 0)
            return &it->value;
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Cookies                                                                  */
/* ------------------------------------------------------------------------ */

static bool is_space(char c) { return c == ' ' || c == '\t'; }

/* Token characters (RFC 9110, 5.6.2). */
static bool is_tchar(char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9'))
        return true;
    return c && strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

static void trim(const char **start, const char **end) {
    while (*start < *end && is_space(**start))
        (*start)++;
    while (*end > *start && is_space((*end)[-1]))
        (*end)--;
}

static int parse_cookie_header(pstrhttp_ctx_t *ctx, const pstring_t *header) {
    const char *p = pstrbuf(header), *end = p + pstrlen(header);

    while (p < end) {
        const char *semi = memchr(p, ';', (size_t)(end - p));
        const char *stop = semi ? semi : end;
        const char *eq = memchr(p, '=', (size_t)(stop - p));
        const char *ns = p, *ne = eq, *vs = eq ? eq + 1 : NULL, *ve = stop;
        pstrhttp__header pair;
        bool ok = eq != NULL;

        p = stop < end ? stop + 1 : end;
        if (!ok)
            continue;

        trim(&ns, &ne);
        trim(&vs, &ve);
        if (ve - vs >= 2 && *vs == '"' && ve[-1] == '"')
            vs++, ve--;

        ok = ne > ns;
        for (const char *c = ns; ok && c < ne; c++)
            ok = is_tchar(*c);
        if (!ok)
            continue;

        pstrwrapb(&pair.name, (char *)ns, (size_t)(ne - ns), (size_t)(ne - ns));
        pstrwrapb(
            &pair.value, (char *)vs, (size_t)(ve - vs), (size_t)(ve - vs)
        );
        if (vecpush(ctx->cookies, &pair, 1))
            return ENOMEM;
    }

    return 0;
}

static int parse_cookies(pstrhttp_ctx_t *ctx) {
    ctx->cookies = vecnew(pstrhttp__header, pstrhttp__ctx_arena(ctx));
    if (!ctx->cookies)
        return ENOMEM;

    VECFOREACH(ctx->headers, it) {
        if (pstrhttp__casecmp(&it->name, "Cookie", 6)
            && parse_cookie_header(ctx, &it->value))
            return ENOMEM;
    }
    return 0;
}

PSTR_API const pstring_t *pstrhttp_cookie(
    pstrhttp_ctx_t *ctx, const char *name
) {
    size_t length;

    if (!ctx || !name)
        return NULL;
    if (!ctx->cookies && parse_cookies(ctx)) {
        ctx->cookies = NULL;
        return NULL;
    }

    length = strlen(name);
    VECFOREACH(ctx->cookies, it) {
        if (pstrequalb(&it->name, name, length) == PSTRING_TRUE)
            return &it->value;
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Authorization                                                            */
/* ------------------------------------------------------------------------ */

/* b64token characters (RFC 6750, 2.1), without the trailing `=`. */
static bool is_b64token(char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9'))
        return true;
    return c && strchr("-._~+/", c) != NULL;
}

PSTR_API const pstring_t *pstrhttp_bearer(pstrhttp_ctx_t *ctx) {
    static const char scheme[] = "bearer";
    const pstring_t *header;
    const char *p, *end, *token;

    /* Two credentials are ambiguous: neither is used. */
    if (!ctx || !(header = pstrhttp_header(ctx, "Authorization", 0))
        || pstrhttp_header(ctx, "Authorization", 1))
        return NULL;

    p = pstrbuf(header);
    end = p + pstrlen(header);
    trim(&p, &end);

    /* The scheme is case-insensitive, then one or more spaces. */
    if ((size_t)(end - p) < sizeof(scheme) || !is_space(p[6]))
        return NULL;
    for (size_t i = 0; i < 6; i++) {
        char c = p[i] >= 'A' && p[i] <= 'Z' ? (char)(p[i] + 32) : p[i];
        if (c != scheme[i])
            return NULL;
    }
    p += 6;
    while (p < end && is_space(*p))
        p++;

    token = p;
    while (p < end && is_b64token(*p))
        p++;
    if (p == token)
        return NULL;
    while (p < end && *p == '=')
        p++;
    if (p != end)
        return NULL;

    pstrwrapb(
        &ctx->bearer,
        (char *)token,
        (size_t)(end - token),
        (size_t)(end - token)
    );
    return &ctx->bearer;
}
