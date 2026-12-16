/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Building the response: status, headers, body and cookies. Header names
    and values are checked here so no backend can be made to write CR, LF
    or NUL, and framing headers stay under the backend's control. */

#include "internal.h"

#include <cpolyfill/io.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Status                                                                   */
/* ------------------------------------------------------------------------ */

const char *pstrhttp__reason(int status) {
    switch (status) {
    case 100:
        return "Continue";
    case 101:
        return "Switching Protocols";
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 203:
        return "Non-Authoritative Information";
    case 204:
        return "No Content";
    case 205:
        return "Reset Content";
    case 206:
        return "Partial Content";
    case 300:
        return "Multiple Choices";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 303:
        return "See Other";
    case 304:
        return "Not Modified";
    case 307:
        return "Temporary Redirect";
    case 308:
        return "Permanent Redirect";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 402:
        return "Payment Required";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 406:
        return "Not Acceptable";
    case 408:
        return "Request Timeout";
    case 409:
        return "Conflict";
    case 410:
        return "Gone";
    case 411:
        return "Length Required";
    case 412:
        return "Precondition Failed";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 416:
        return "Range Not Satisfiable";
    case 417:
        return "Expectation Failed";
    case 418:
        return "I'm a teapot";
    case 421:
        return "Misdirected Request";
    case 422:
        return "Unprocessable Content";
    case 425:
        return "Too Early";
    case 426:
        return "Upgrade Required";
    case 428:
        return "Precondition Required";
    case 429:
        return "Too Many Requests";
    case 431:
        return "Request Header Fields Too Large";
    case 451:
        return "Unavailable For Legal Reasons";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    case 505:
        return "HTTP Version Not Supported";
    default:
        return "Unknown";
    }
}

static bool valid_status(int status) { return status >= 100 && status <= 599; }

bool pstrhttp__response_has_body(const pstrhttp_ctx_t *ctx) {
    int s = ctx->status;
    return ctx->method != PSTRHTTP_HEAD && s >= 200 && s != 204 && s != 304;
}

PSTR_API void pstrhttp_status(pstrhttp_ctx_t *ctx, int status) {
    if (!ctx)
        return;

    if (!valid_status(status)) {
        pstrhttp_log(
            ctx, PSTRHTTP_LOG_WARN, "pstrhttp_status: invalid status %d", status
        );
        return;
    }
    ctx->status = status;
}

PSTR_API int pstrhttp_get_status(pstrhttp_ctx_t *ctx) {
    return ctx ? ctx->status : 0;
}

/* ------------------------------------------------------------------------ */
/* Headers                                                                  */
/* ------------------------------------------------------------------------ */

static bool is_tchar(char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9'))
        return true;
    return c && strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

int pstrhttp__check_name(const char *name, size_t length) {
    if (length == 0)
        return EINVAL;
    for (size_t i = 0; i < length; i++) {
        if (!is_tchar(name[i]))
            return EINVAL;
    }
    return 0;
}

/* Field values: visible characters, spaces, tabs and obs-text. Other
   control characters, CR, LF and NUL among them, are rejected. */
int pstrhttp__check_value(const char *value, size_t length) {
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F)
            return EINVAL;
    }
    return 0;
}

/* Framing is the backend's job: a handler writing these could make the
   response disagree with its body. */
static bool reserved(const char *name, size_t length) {
    pstring_t n;

    pstrwrapb(&n, (char *)name, length, length);
    return pstrhttp__casecmp(&n, "Content-Length", 14)
        || pstrhttp__casecmp(&n, "Transfer-Encoding", 17);
}

int pstrhttp__add_header(
    pstrhttp_ctx_t *ctx,
    const char *name,
    size_t nameLength,
    const char *value,
    size_t valueLength
) {
    pstrhttp__header h;

    if (pstrhttp__ctx_strdup(ctx, &h.name, name, nameLength)
        || pstrhttp__ctx_strdup(ctx, &h.value, value, valueLength)
        || vecpush(ctx->resHeaders, &h, 1))
        return ENOMEM;
    return 0;
}

static void remove_all(pstrhttp_ctx_t *ctx, const char *name, size_t length) {
    for (size_t i = 0; i < veclen(ctx->resHeaders);) {
        if (pstrhttp__casecmp(&vecptr(ctx->resHeaders, i)->name, name, length))
            vecremove(ctx->resHeaders, NULL, i, 1);
        else
            i++;
    }
}

static int checked(pstrhttp_ctx_t *ctx, const char *name, const char *value) {
    size_t nl, vl;

    if (!ctx || !name || !value)
        return EINVAL;

    nl = strlen(name);
    vl = strlen(value);
    if (pstrhttp__check_name(name, nl) || pstrhttp__check_value(value, vl)
        || reserved(name, nl))
        return EINVAL;
    return 0;
}

PSTR_API int pstrhttp_set_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
) {
    int rc = checked(ctx, name, value);

    if (rc)
        return rc;

    remove_all(ctx, name, strlen(name));
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

PSTR_API int pstrhttp_add_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
) {
    int rc = checked(ctx, name, value);

    if (rc)
        return rc;
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

PSTR_API int pstrhttp_remove_header(pstrhttp_ctx_t *ctx, const char *name) {
    if (!ctx || !name)
        return EINVAL;

    remove_all(ctx, name, strlen(name));
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Body                                                                     */
/* ------------------------------------------------------------------------ */

void pstrhttp__body_reset(pstrhttp_ctx_t *ctx) {
    pstrcut(&ctx->resBody, 0, 0);
    ctx->streaming = false;
    if (ctx->resFd >= 0) {
        pf_close(ctx->resFd);
        ctx->resFd = -1;
    }
}

int pstrhttp__fd_to_body(pstrhttp_ctx_t *ctx) {
    int fd = ctx->resFd, rc = 0;
    uint64_t done = 0;
    char buf[16384];

    ctx->resFd = -1;
    pstrcut(&ctx->resBody, 0, 0);
    if (ctx->resLength > SIZE_MAX - 1
        || pstrreserve(&ctx->resBody, (size_t)ctx->resLength)) {
        pf_close(fd);
        return ENOMEM;
    }

    while (!rc && done < ctx->resLength) {
        uint64_t want = ctx->resLength - done;
        pf_ssize_t n = pf_pread(
            fd,
            buf,
            want < sizeof(buf) ? (size_t)want : sizeof(buf),
            (pf_off_t)(ctx->resOffset + done)
        );

        if (n <= 0)
            rc = n < 0 ? errno : EIO; /* Shorter than announced */
        else if (pstrcatb(&ctx->resBody, buf, (size_t)n))
            rc = ENOMEM;
        else
            done += (uint64_t)n;
    }

    pf_close(fd);
    return rc;
}

PSTR_API pstring_t *pstrhttp_res_body(pstrhttp_ctx_t *ctx) {
    return ctx ? &ctx->resBody : NULL;
}

PSTR_API int pstrhttp_send(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *type,
    const char *data,
    size_t length
) {
    int rc;

    if (!ctx || !valid_status(status) || (!data && length))
        return -EINVAL;

    rc = pstrhttp_set_header(
        ctx, "Content-Type", type ? type : "text/plain; charset=utf-8"
    );
    if (rc)
        return -rc;

    pstrhttp__body_reset(ctx);
    if (pstrcatb(&ctx->resBody, data, length))
        return -ENOMEM;

    ctx->status = status;
    return PSTRHTTP_END;
}

PSTR_API int pstrhttp_redirect(
    pstrhttp_ctx_t *ctx, int status, const char *location
) {
    int rc;

    if (!ctx || !location
        || (status != 301 && status != 302 && status != 303 && status != 307
            && status != 308))
        return -EINVAL;

    rc = pstrhttp_set_header(ctx, "Location", location);
    if (rc)
        return -rc;

    pstrhttp__body_reset(ctx);
    ctx->status = status;
    return PSTRHTTP_END;
}

/* ------------------------------------------------------------------------ */
/* Cookies                                                                  */
/* ------------------------------------------------------------------------ */

/* cookie-octet (RFC 6265, 4.1.1): no spaces, quotes, commas, semicolons
   or backslashes. */
static bool cookie_octets(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x21 || c > 0x7E || c == '"' || c == ',' || c == ';'
            || c == '\\')
            return false;
    }
    return true;
}

/* Path and Domain: printable, no semicolons. */
static bool attribute(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c > 0x7E || c == ';')
            return false;
    }
    return true;
}

PSTR_API int pstrhttp_set_cookie(
    pstrhttp_ctx_t *ctx, const struct pstrhttp_cookie *cookie
) {
    unsigned same = 0, flags;
    pstring_t out;
    int rc;

    if (!ctx || !cookie || !cookie->name)
        return EINVAL;

    flags = cookie->flags;
    same = flags
        & (PSTRHTTP_COOKIE_LAX | PSTRHTTP_COOKIE_STRICT | PSTRHTTP_COOKIE_NONE);
    if (pstrhttp__check_name(cookie->name, strlen(cookie->name))
        || (cookie->value && !cookie_octets(cookie->value))
        || (cookie->path && !attribute(cookie->path))
        || (cookie->domain && !attribute(cookie->domain)) || (same & (same - 1))
        || ((flags & PSTRHTTP_COOKIE_NONE)
            && !(flags & PSTRHTTP_COOKIE_SECURE)))
        return EINVAL;

    if (pstralloc(&out, 64, pstrhttp__ctx_arena(ctx)))
        return ENOMEM;

    rc = pstrfmt(
        &out,
        "%s=%s; Path=%s",
        cookie->name,
        cookie->value ? cookie->value : "",
        cookie->path ? cookie->path : "/"
    );
    if (!rc && cookie->domain)
        rc = pstrfmt(&out, "; Domain=%s", cookie->domain);
    if (!rc && cookie->maxAge > 0)
        rc = pstrfmt(&out, "; Max-Age=%lld", (long long)cookie->maxAge);
    if (!rc && cookie->maxAge < 0)
        rc = pstrcats(
            &out, "; Max-Age=0; Expires=Thu, 01 Jan 1970 00:00:00 GMT", 0
        );
    if (!rc && (flags & PSTRHTTP_COOKIE_SECURE))
        rc = pstrcats(&out, "; Secure", 0);
    if (!rc && (flags & PSTRHTTP_COOKIE_HTTPONLY))
        rc = pstrcats(&out, "; HttpOnly", 0);
    if (!rc && same)
        rc = pstrcats(
            &out,
            same == PSTRHTTP_COOKIE_LAX          ? "; SameSite=Lax"
                : same == PSTRHTTP_COOKIE_STRICT ? "; SameSite=Strict"
                                                 : "; SameSite=None",
            0
        );
    if (rc)
        return ENOMEM;

    return pstrhttp__add_header(
        ctx, "Set-Cookie", 10, pstrbuf(&out), pstrlen(&out)
    );
}
