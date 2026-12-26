/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Compressed responses, with gzip.

    The settings are a keyed value, so the nearest `pstrhttp_use_compression`
    wins. Compressing isn't a hook: the pipeline does it after the last AFTER
    hook, so hooks only see plain bodies, wherever they are attached. It runs
    like a hook otherwise, on a worker if there are any.

    A response that isn't compressed for whatever reason, such as a lack of
    memory, is sent as it is.
*/

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/accept.h"
#include "http/response.h"
#include "middleware/middleware.h"

#include <errno.h>
#include <string.h>

#ifdef PSTRHTTP_HAS_ZLIB
    #include <cpolyfill/io.h>
    #include <pstring/transform.h>
    #include <zlib.h>
#endif

#define DEFAULT_LEVEL 6
#define DEFAULT_MIN 1024
#define DEFAULT_MAX ((size_t)1 << 20)

PSTRHTTP_KEY(static, COMPRESSION_KEY, "compression");

struct compression {
    int level; /** 1 to 9, or -1 for none */
    size_t min, max;
};

bool pstrhttp__compress_wanted(const pstrhttp_ctx_t *ctx) {
    const struct compression *c;

    if (ctx->compressDone)
        return false;
    c = pstrhttp__route_value(ctx->route, &COMPRESSION_KEY);
    return c && c->level > 0;
}

#ifdef PSTRHTTP_HAS_ZLIB

/* ---- Headers ---- */

/* Returns the first response header named `name`, or NULL. */
static pstrhttp__header *find(pstrhttp_ctx_t *ctx, const char *name) {
    size_t length = strlen(name);

    VECFOREACH(ctx->resHeaders, h) {
        if (pstrhttp__casecmp(&h->name, name, length))
            return h;
    }
    return NULL;
}

/* Whether a response header named `name` has `item` in its list. */
static bool lists(pstrhttp_ctx_t *ctx, const char *name, const char *item) {
    size_t length = strlen(name);

    VECFOREACH(ctx->resHeaders, h) {
        const char *in = pstrbuf(&h->value), *end = in + pstrlen(&h->value);
        pstring_t found;

        if (!pstrhttp__casecmp(&h->name, name, length))
            continue;
        while (pstrhttp__next_item(&in, end, &found)) {
            if (pstrhttp__casecmp(&found, item, strlen(item)))
                return true;
        }
    }
    return false;
}

static int add_vary(pstrhttp_ctx_t *ctx) {
    if (lists(ctx, "Vary", "Accept-Encoding") || lists(ctx, "Vary", "*"))
        return 0;
    return pstrhttp__add_header(ctx, "Vary", 4, "Accept-Encoding", 15);
}

/* Whether the client takes gzip, and doesn't like plain responses more. */
static bool accepts_gzip(pstrhttp_ctx_t *ctx) {
    int gzip = -1, any = -1, identity = -1;
    const pstring_t *h;

    for (size_t i = 0; (h = pstrhttp_header(ctx, "Accept-Encoding", i)); i++) {
        const char *in = pstrbuf(h), *end = in + pstrlen(h);
        struct pstrhttp__accept a;

        while (pstrhttp__next_accept(&in, end, &a)) {
            if (pstrhttp__casecmp(&a.name, "gzip", 4)
                || pstrhttp__casecmp(&a.name, "x-gzip", 6))
                gzip = a.quality;
            else if (pstrhttp__casecmp(&a.name, "identity", 8))
                identity = a.quality;
            else if (pstrhttp__casecmp(&a.name, "*", 1))
                any = a.quality;
        }
    }
    if (gzip < 0)
        gzip = any;
    return gzip > 0 && gzip >= identity;
}

/* Text formats. Images, archives and the like are compressed already. */
static bool compressible(const pstring_t *type) {
    static const char *const types[] = {
        "application/json", "application/javascript",   "application/xml",
        "application/wasm", "application/x-javascript", "image/bmp",
        "image/x-icon",     "image/vnd.microsoft.icon", "font/ttf",
        "font/otf",
    };
    const char *s = pstrbuf(type), *end = s + pstrlen(type);
    const char *semi = pstrlen(type) ? memchr(s, ';', pstrlen(type)) : NULL;
    size_t length;

    if (semi)
        end = semi;
    pstrhttp__trim(&s, &end);
    length = (size_t)(end - s);

    if (length > 5
        && (pstrhttp__same(s, 5, "text/") || pstrhttp__same(end - 4, 4, "+xml")
            || pstrhttp__same(end - 5, 5, "+json")))
        return true;
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++) {
        if (pstrhttp__same(s, length, types[i]))
            return true;
    }
    return false;
}

static bool is_strong(const pstring_t *etag) {
    return pstrlen(etag) > 0 && pstrbuf(etag)[0] == '"';
}

/* Sets `out` to the weak form of a strong `etag`. */
static int weaken(pstrhttp_ctx_t *ctx, pstring_t *out, const pstring_t *etag) {
    size_t length = pstrlen(etag);
    char *text = allocate(pstrhttp__ctx_arena(ctx), length + 3);

    if (!text)
        return ENOMEM;
    memcpy(text, "W/", 2);
    memcpy(text + 2, pstrbuf(etag), length);
    text[length + 2] = '\0';
    *out = pstrhttp__slice(text, length + 2);
    return 0;
}

/* A 304 has the headers of the response that the client keeps. If it sent the
   weak form of the ETag, that was a compressed one. */
static void not_modified(pstrhttp_ctx_t *ctx) {
    pstrhttp__header *etag;
    const pstring_t *h;
    pstring_t weak;

    if (add_vary(ctx) || !(etag = find(ctx, "ETag")) || !is_strong(&etag->value)
        || weaken(ctx, &weak, &etag->value))
        return;
    for (size_t i = 0; (h = pstrhttp_header(ctx, "If-None-Match", i)); i++) {
        const char *in = pstrbuf(h), *end = in + pstrlen(h);
        size_t length = pstrlen(&weak);

        for (; (size_t)(end - in) >= length; in++) {
            if (memcmp(in, pstrbuf(&weak), length) == 0) {
                etag->value = weak;
                return;
            }
        }
    }
}

    /* ---- Compressing ---- */

    /* zlib doesn't tell the size of what it frees: it is kept in front. */
    #define PREFIX 16

static voidpf z_alloc(voidpf srv, uInt items, uInt size) {
    size_t total = (size_t)items * size + PREFIX;
    char *p;

    if (size && items > (SIZE_MAX - PREFIX) / size)
        return Z_NULL;
    if (!(p = pstrhttp__alloc(srv, total)))
        return Z_NULL;
    memcpy(p, &total, sizeof(total));
    return p + PREFIX;
}

static void z_free(voidpf srv, voidpf address) {
    char *p = (char *)address - PREFIX;
    size_t total;

    memcpy(&total, p, sizeof(total));
    pstrhttp__free(srv, p, total);
}

/* Returns the next part of the body, at most `max` bytes of it from `at`, or
   NULL if the file can't be read. `*n` gets the size. */
static const char *body_part(
    pstrhttp_ctx_t *ctx, uint64_t at, char *buf, size_t max, size_t *n
) {
    pf_ssize_t got;

    if (ctx->resFd < 0) {
        size_t left = pstrlen(&ctx->resBody) - (size_t)at;

        *n = left < max ? left : max;
        return pstrbuf(&ctx->resBody) + at;
    }
    if (ctx->resLength - at < max)
        max = (size_t)(ctx->resLength - at);
    got = pf_pread(ctx->resFd, buf, max, (pf_off_t)(ctx->resOffset + at));
    *n = got > 0 ? (size_t)got : 0;
    return got > 0 ? buf : NULL;
}

/* Compresses the `length` bytes of the body into `out`. Returns false on
   failure, or if the result isn't smaller. */
static bool gzip(
    pstrhttp_ctx_t *ctx, int level, uint64_t length, pstring_t *out
) {
    z_stream z = { .zalloc = z_alloc, .zfree = z_free, .opaque = ctx->srv };
    char in[16384];
    unsigned char buf[16384];
    uint64_t done = 0;
    int rc = Z_OK;

    /* 16 more than the size of the window is for the gzip format. */
    if (deflateInit2(
            &z, level, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY
        )
        != Z_OK)
        return false;

    while (rc == Z_OK) {
        size_t n;

        if (z.avail_in == 0 && done < length) {
            const char *part = body_part(ctx, done, in, sizeof(in), &n);

            if (!part) {
                rc = Z_ERRNO;
                break;
            }
            z.next_in = (z_const Bytef *)part;
            z.avail_in = (uInt)n;
            done += n;
        }
        z.next_out = buf;
        z.avail_out = sizeof(buf);
        rc = deflate(&z, done == length ? Z_FINISH : Z_NO_FLUSH);
        n = sizeof(buf) - z.avail_out;
        if (pstrlen(out) + n >= length || pstrcatb(out, (char *)buf, n))
            rc = Z_BUF_ERROR;
    }
    deflateEnd(&z);
    return rc == Z_STREAM_END;
}

int pstrhttp__compress(pstrhttp_ctx_t *ctx) {
    const struct compression *c = pstrhttp__route_value(
        ctx->route, &COMPRESSION_KEY
    );
    const pstrhttp__header *type;
    pstrhttp__header *etag;
    pstring_t out, weak = { 0 };
    uint64_t length;

    ctx->compressDone = true;
    if (ctx->status == 304) {
        not_modified(ctx);
        return PSTRHTTP_NEXT;
    }

    length = ctx->resFd >= 0 ? ctx->resLength : pstrlen(&ctx->resBody);
    if (!pstrhttp__status_has_body(ctx->status) || ctx->streaming
        || !(type = find(ctx, "Content-Type")) || !compressible(&type->value)
        || find(ctx, "Content-Encoding")
        || lists(ctx, "Cache-Control", "no-transform"))
        return PSTRHTTP_NEXT;

    /* A range is one of the plain response. */
    if (ctx->status == 206 || find(ctx, "Content-Range")) {
        add_vary(ctx);
        return PSTRHTTP_NEXT;
    }
    if (length < c->min || length > c->max || add_vary(ctx)
        || !accepts_gzip(ctx)
        || pstralloc(&out, (size_t)length / 4 + 64, pstrhttp__ctx_arena(ctx)))
        return PSTRHTTP_NEXT;

    /* Everything that can fail comes before the first change. */
    etag = find(ctx, "ETag");
    if (!gzip(ctx, c->level, length, &out)
        || (etag && is_strong(&etag->value) && weaken(ctx, &weak, &etag->value))
        || pstrhttp__add_header(ctx, "Content-Encoding", 16, "gzip", 4)) {
        pstrfree(&out);
        return PSTRHTTP_NEXT;
    }

    /* The bytes differ, and ranges only exist of the plain ones. */
    if (pstrlen(&weak))
        find(ctx, "ETag")->value = weak;
    pstrhttp_remove_header(ctx, "Accept-Ranges");
    pstrhttp__body_reset(ctx);
    pstrfree(&ctx->resBody);
    ctx->resBody = out;
    return PSTRHTTP_NEXT;
}

#else /* PSTRHTTP_HAS_ZLIB */

int pstrhttp__compress(pstrhttp_ctx_t *ctx) {
    ctx->compressDone = true;
    return PSTRHTTP_NEXT;
}

#endif /* PSTRHTTP_HAS_ZLIB */

/* ---- Builder ---- */

PSTR_API int pstrhttp_use_compression(
    pstrhttp_node_t *node, const struct pstrhttp_compression *options
) {
    static const char call[] = "pstrhttp_use_compression";
    static const struct pstrhttp_compression defaults = { 0 };
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    struct compression *c;

    if (!srv)
        return pstrhttp__sticky(node);
    if (!options)
        options = &defaults;
    if (options->level < -1 || options->level > 9)
        return pstrhttp__fail_at(node, EINVAL, call, "invalid level");
#ifndef PSTRHTTP_HAS_ZLIB
    if (options->level >= 0)
        return pstrhttp__fail_at(node, ENOTSUP, call, "built without zlib");
#endif

    c = zallocate(pstrhttp__arena(srv), sizeof(*c));
    if (!c)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    c->level = options->level ? options->level : DEFAULT_LEVEL;
    c->min = options->minLength ? options->minLength : DEFAULT_MIN;
    c->max = options->maxLength ? options->maxLength : DEFAULT_MAX;
    return pstrhttp_set(node, &COMPRESSION_KEY, c, NULL);
}
