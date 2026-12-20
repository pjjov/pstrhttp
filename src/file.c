/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  File responses: `pstrhttp_send_fd`, `pstrhttp_send_file`, and what
    `pstrhttp_static` shares with them (content types, validators,
    conditional and range requests, RFC 9110 sections 8.8, 13 and 14).

    Validators are a strong ETag built from the size and the modification
    time in nanoseconds, and `Last-Modified`. Conditionals: `If-None-Match`
    (weak comparison), else `If-Modified-Since`, for GET and HEAD.
    `Range` is served for GET when it holds one byte range and `If-Range`
    (if any) matches; other forms, including several ranges, are ignored
    as RFC 9110 allows, and the whole file is sent. Request headers are
    hostile: every parser here is bounded and rejects what it doesn't
    fully understand.
*/

#include "file.h"
#include "ctx.h"
#include "response.h"
#include "syntax.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <inttypes.h>
#include <pstring/encoding.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------------ */
/* Validators                                                               */
/* ------------------------------------------------------------------------ */

/* Writes the strong ETag of a file, quotes included. */
static void make_etag(const pf_stat_t *st, char out[48]) {
    uint64_t ns = (uint64_t)st->mtime.tv_sec * 1000000000u
        + (uint64_t)st->mtime.tv_nsec;

    snprintf(out, 48, "\"%" PRIx64 "-%" PRIx64 "\"", st->size, ns);
}

/* Tests `If-None-Match` (`*` or a list of entity tags, weak comparison).
   Returns true if one matches. Malformed lists match nothing. */
static bool none_match(const pstring_t *value, const char *etag) {
    const char *s = pstrbuf(value), *end = s + pstrlen(value);
    size_t etagLength = strlen(etag);

    for (;;) {
        const char *open, *close;

        while (s < end && (*s == ' ' || *s == '\t' || *s == ','))
            s++;
        if (s == end)
            return false;
        if (*s == '*')
            return true;
        if (end - s >= 2 && s[0] == 'W' && s[1] == '/')
            s += 2;
        if (s == end || *s != '"')
            return false;

        open = s;
        close = memchr(open + 1, '"', (size_t)(end - open - 1));
        if (!close)
            return false;
        if ((size_t)(close - open + 1) == etagLength
            && memcmp(open, etag, etagLength) == 0)
            return true;
        s = close + 1;
    }
}

/* Tests `If-Range`: an exact strong ETag, or the `Last-Modified` date. */
static bool if_range(const pstring_t *value, const char *etag, time_t mtime) {
    time_t date;

    if (pstrlen(value) && pstrbuf(value)[0] == '"')
        return pstrlen(value) == strlen(etag)
            && memcmp(pstrbuf(value), etag, pstrlen(value)) == 0;
    return pstrhttp__parse_date(value, &date) && date == mtime;
}

/* ------------------------------------------------------------------------ */
/* Ranges                                                                   */
/* ------------------------------------------------------------------------ */

enum range {
    RANGE_NONE,  /** Serve the whole file */
    RANGE_OK,    /** Serve `[first, last]` */
    RANGE_UNSAT, /** 416 */
};

/* Reads a decimal number without overflow. Returns false if there are no
   digits or it is too large. */
static bool number(const char **s, const char *end, uint64_t *out) {
    const char *start = *s;

    *out = 0;
    while (*s < end && pf_isdigit(**s)) {
        uint64_t d = (uint64_t)(**s - '0');
        if (*out > (UINT64_MAX - d) / 10)
            return false;
        *out = *out * 10 + d;
        ++*s;
    }
    return *s > start;
}

/* Parses `Range: bytes=first-last`, `first-` or `-suffix`. */
static enum range parse_range(
    const pstring_t *value, uint64_t size, uint64_t *first, uint64_t *last
) {
    const char *s = pstrbuf(value), *end = s + pstrlen(value);
    uint64_t a = 0, b = 0;
    bool hasA, hasB;

    if (pstrlen(value) < 6 || !pstrhttp__same(s, 6, "bytes="))
        return RANGE_NONE;
    s += 6;

    hasA = number(&s, end, &a);
    if (s == end || *s != '-')
        return RANGE_NONE;
    s++;
    hasB = number(&s, end, &b);
    if (s != end || (!hasA && !hasB))
        return RANGE_NONE; /* Also several ranges: the whole file */

    if (!hasA) {
        /* The last `b` bytes. */
        if (b == 0 || size == 0)
            return RANGE_UNSAT;
        *first = b >= size ? 0 : size - b;
        *last = size - 1;
        return RANGE_OK;
    }

    if (hasB && b < a)
        return RANGE_NONE; /* Invalid: ignored */
    if (a >= size)
        return RANGE_UNSAT;
    *first = a;
    *last = !hasB || b >= size ? size - 1 : b;
    return RANGE_OK;
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_send_fd(
    pstrhttp_ctx_t *ctx,
    int fd,
    int64_t offset,
    int64_t length,
    const char *type
) {
    int rc;

    if (!ctx || fd < 0 || offset < 0 || length < 0) {
        if (fd >= 0)
            pf_close(fd);
        return -EINVAL;
    }

    if (type) {
        rc = pstrhttp_set_header(ctx, "Content-Type", type);
        if (rc) {
            pf_close(fd);
            return -rc;
        }
    }

    pstrhttp__body_reset(ctx);
    ctx->resFd = fd;
    ctx->resOffset = (uint64_t)offset;
    ctx->resLength = (uint64_t)length;
    return PSTRHTTP_END;
}

/* `Content-Disposition: attachment` with an ASCII fallback name and the
   UTF-8 name percent-encoded (RFC 6266). */
static int disposition(pstrhttp_ctx_t *ctx, const char *name) {
    const char *base = strrchr(name, '/');
    pstring_t v = { 0 }, text;
    int rc;

    base = base ? base + 1 : name;
    rc = pstralloc(&v, 64, pstrhttp__ctx_arena(ctx));
    if (!rc)
        rc = pstrcats(&v, "attachment; filename=\"", 0);
    for (const char *p = base; !rc && *p; p++) {
        unsigned char c = (unsigned char)*p;
        char safe = c >= 0x20 && c < 0x7f && c != '"' && c != '\\' ? (char)c
                                                                   : '_';
        rc = pstrcatb(&v, &safe, 1);
    }
    if (!rc)
        rc = pstrcats(&v, "\"; filename*=UTF-8''", 0);
    text = pstrhttp__slice(base, strlen(base));
    if (!rc)
        rc = pstrenc_url(&v, &text);
    if (!rc)
        rc = pstrhttp__add_header(
            ctx, "Content-Disposition", 19, pstrbuf(&v), pstrlen(&v)
        );
    return rc ? ENOMEM : 0;
}

int pstrhttp__file_respond(
    pstrhttp_ctx_t *ctx, int fd, const char *name, unsigned flags
) {
    const pstring_t *h;
    char etag[48], date[64], value[96];
    uint64_t first = 0, last = 0, size;
    enum range range = RANGE_NONE;
    bool notModified = false;
    pf_stat_t st;
    int rc = 0;

    if (pf_fstat(fd, &st)) {
        rc = errno;
        pf_close(fd);
        return -rc;
    }
    if (st.type != PF_FILE_REGULAR) {
        pf_close(fd);
        return st.type == PF_FILE_DIR ? -EISDIR : -EACCES;
    }
    size = st.size;

    make_etag(&st, etag);
    pstrhttp__http_date(st.mtime.tv_sec, date);

    /* Validators also go on 304 responses. */
    pstrhttp_remove_header(ctx, "Content-Range");
    if (pstrhttp_set_header(ctx, "ETag", etag)
        || pstrhttp_set_header(ctx, "Last-Modified", date)
        || pstrhttp_set_header(ctx, "Accept-Ranges", "bytes")
        || ((flags & PSTRHTTP_FILE_IMMUTABLE)
            && pstrhttp_set_header(
                ctx, "Cache-Control", "public, max-age=31536000, immutable"
            ))
        || ((flags & PSTRHTTP_FILE_DOWNLOAD) && disposition(ctx, name))) {
        pf_close(fd);
        return -ENOMEM;
    }

    if (ctx->method == PSTRHTTP_GET || ctx->method == PSTRHTTP_HEAD) {
        time_t since;

        if ((h = pstrhttp_header(ctx, "If-None-Match", 0)))
            notModified = none_match(h, etag);
        else if ((h = pstrhttp_header(ctx, "If-Modified-Since", 0)))
            notModified = pstrhttp__parse_date(h, &since)
                && st.mtime.tv_sec <= since;
    }
    if (notModified) {
        pf_close(fd);
        pstrhttp__body_reset(ctx);
        pstrhttp_remove_header(ctx, "Content-Type");
        ctx->status = 304;
        return PSTRHTTP_END;
    }

    if (ctx->method == PSTRHTTP_GET && (h = pstrhttp_header(ctx, "Range", 0))) {
        const pstring_t *ifRange = pstrhttp_header(ctx, "If-Range", 0);

        if (!ifRange || if_range(ifRange, etag, st.mtime.tv_sec))
            range = parse_range(h, size, &first, &last);
    }

    if (range == RANGE_UNSAT) {
        pf_close(fd);
        snprintf(value, sizeof(value), "bytes */%" PRIu64, size);
        rc = pstrhttp_send(ctx, 416, NULL, NULL, 0);
        if (rc == PSTRHTTP_END
            && pstrhttp_set_header(ctx, "Content-Range", value))
            rc = -ENOMEM;
        return rc;
    }

    if (range == RANGE_OK) {
        snprintf(
            value,
            sizeof(value),
            "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64,
            first,
            last,
            size
        );
        if (pstrhttp_set_header(ctx, "Content-Range", value)) {
            pf_close(fd);
            return -ENOMEM;
        }
        ctx->status = 206;
    } else {
        first = 0;
        last = size - 1; /* Unused when size == 0 */
        ctx->status = 200;
    }

    return pstrhttp_send_fd(
        ctx,
        fd,
        (int64_t)first,
        size ? (int64_t)(last - first + 1) : 0,
        pstrhttp__content_type(name)
    );
}

PSTR_API int pstrhttp_send_file(
    pstrhttp_ctx_t *ctx, const char *path, unsigned flags
) {
    int fd;

    if (!ctx || !path)
        return -EINVAL;

    fd = pf_open(path, PF_O_RDONLY | PF_O_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    return pstrhttp__file_respond(ctx, fd, path, flags);
}
