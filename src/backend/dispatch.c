/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  In-process backend behind `pstrhttp_dispatch`. It is never selected by
    `pstrhttp_open`: contexts carry their own backend, so any open server,
    whatever its backend, can also dispatch requests in process. */

#include "backend.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* One dispatched exchange, on the stack of `pstrhttp_dispatch`. */
struct conn {
    struct pstrhttp_response *out;
    bool sent;
    int error;

    /* `unpark` may come from any thread. */
    pf_mtx_t lock;
    pf_cnd_t cond;
    bool unparked;
};

static int dispatch_send(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    pstring_t headers = { 0 }, body = { 0 };
    size_t length = pstrlen(&ctx->resBody);
    int s = ctx->status, rc = 0;

    VECFOREACH(ctx->resHeaders, h) {
        if (!rc)
            rc = pstrfmt(&headers, "%P: %P\r\n", &h->name, &h->value);
    }

    /* Like a real server: HEAD announces the length of the GET body. */
    if (!rc && s >= 200 && s != 204 && s != 304)
        rc = pstrfmt(&headers, "Content-Length: %zu\r\n", length);
    if (!rc && pstrhttp__response_has_body(ctx))
        rc = pstrcatb(&body, pstrbuf(&ctx->resBody), length);

    if (rc) {
        pstrfree(&headers);
        pstrfree(&body);
        c->error = ENOMEM;
    } else {
        c->out->status = s;
        c->out->headers = headers;
        c->out->body = body;
    }

    c->sent = true;
    pstrhttp__exchange_done(ctx);
    return c->error;
}

static int dispatch_park(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return 0;
}

static void dispatch_unpark(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;

    /* Signalled under the lock, so `c` lives until this returns. */
    pf_mtx_lock(&c->lock);
    c->unparked = true;
    pf_cnd_signal(&c->cond);
    pf_mtx_unlock(&c->lock);
}

const struct pstrhttp__backend pstrhttp__backend_dispatch = {
    .name = "dispatch",
    .id = PSTRHTTP_BACKEND_AUTO,
    .caps = PSTRHTTP__CAP_SUSPEND,
    .create = pstrhttp__stub_create,
    .destroy = pstrhttp__stub_server,
    .run = pstrhttp__stub_run,
    .start = pstrhttp__stub_run,
    .stop = pstrhttp__stub_server,
    .join = pstrhttp__stub_server,
    .port = pstrhttp__stub_port,
    .send = dispatch_send,
    .park = dispatch_park,
    .unpark = dispatch_unpark,
    .kick = pstrhttp__stub_ctx_void,
    .upgrade = pstrhttp__stub_ctx,
};

/* ------------------------------------------------------------------------ */
/* pstrhttp_dispatch                                                        */
/* ------------------------------------------------------------------------ */

/* Slices a C string that the slice won't write to. */
static void wrap(pstring_t *out, const char *str) {
    pstrwrap(out, (char *)str, 0, 0);
}

static bool has_framing(const struct pstrhttp_request *req) {
    pstring_t name;

    for (size_t i = 0; i < req->headerCount; i++) {
        wrap(&name, req->headers[i].name);
        if (pstrhttp__casecmp(&name, "Content-Length", 14)
            || pstrhttp__casecmp(&name, "Transfer-Encoding", 17))
            return true;
    }
    return false;
}

/* Starts the exchange; header arrays only live during this call. */
static pstrhttp_ctx_t *begin(
    pstrhttp_t *srv, struct conn *c, const struct pstrhttp_request *req
) {
    size_t count = req->headerCount + 1, size = count * sizeof(pstring_t);
    struct pstrhttp__request r = { 0 };
    pstring_t *names, *values;
    pstrhttp_ctx_t *ctx = NULL;
    char length[32];

    names = pstrhttp__alloc(srv, size);
    values = pstrhttp__alloc(srv, size);
    if (!names || !values) {
        errno = ENOMEM;
        goto done;
    }

    for (size_t i = 0; i < req->headerCount; i++) {
        wrap(&names[i], req->headers[i].name);
        wrap(&values[i], req->headers[i].value);
    }
    r.headerCount = req->headerCount;

    if (req->bodyLength && !has_framing(req)) {
        snprintf(length, sizeof(length), "%zu", req->bodyLength);
        wrap(&names[r.headerCount], "Content-Length");
        wrap(&values[r.headerCount], length);
        r.headerCount++;
    }

    wrap(&r.method, req->method ? req->method : "GET");
    wrap(&r.target, req->url);
    wrap(&r.remoteAddr, req->remoteAddr ? req->remoteAddr : "127.0.0.1");
    r.headerNames = names;
    r.headerValues = values;

    ctx = pstrhttp__exchange_begin(srv, &pstrhttp__backend_dispatch, c, &r);

done:
    pstrhttp__free(srv, names, size);
    pstrhttp__free(srv, values, size);
    return ctx;
}

static bool valid_request(const struct pstrhttp_request *req) {
    if (!req->url || (!req->body && req->bodyLength)
        || (!req->headers && req->headerCount))
        return false;

    for (size_t i = 0; i < req->headerCount; i++) {
        if (!req->headers[i].name || !req->headers[i].value)
            return false;
    }
    return true;
}

PSTR_API int pstrhttp_dispatch(
    pstrhttp_t *srv,
    const struct pstrhttp_request *req,
    struct pstrhttp_response *out
) {
    struct conn c = { 0 };
    pstrhttp_ctx_t *ctx;

    if (out)
        memset(out, 0, sizeof(*out));
    if (!srv || !req || !out || !valid_request(req)
        || (srv->state != PSTRHTTP__READY && srv->state != PSTRHTTP__RUNNING))
        return EINVAL;

    c.out = out;
    if (pf_mtx_init(&c.lock, pf_mtx_plain) != pf_thrd_success)
        return ENOMEM;
    if (pf_cnd_init(&c.cond) != pf_thrd_success) {
        pf_mtx_destroy(&c.lock);
        return ENOMEM;
    }

    ctx = begin(srv, &c, req);
    if (!ctx) {
        c.error = errno;
        goto done;
    }

    while (!c.sent) {
        if (pstrhttp__exchange_run(ctx) == PSTRHTTP__RUN_BODY) {
            if (!req->bodyLength
                || !pstrhttp__exchange_body(ctx, req->body, req->bodyLength))
                pstrhttp__exchange_body(ctx, NULL, 0);
            continue;
        }
        if (c.sent)
            break;

        /* Parked: wait for `pstrhttp_resume`, from any thread. */
        pf_mtx_lock(&c.lock);
        while (!c.unparked)
            pf_cnd_wait(&c.cond, &c.lock);
        c.unparked = false;
        pf_mtx_unlock(&c.lock);
    }

done:
    pf_cnd_destroy(&c.cond);
    pf_mtx_destroy(&c.lock);
    return c.error;
}

PSTR_API const char *pstrhttp_response_header(
    const struct pstrhttp_response *res, const char *name, size_t *length
) {
    const char *p, *end;
    size_t nameLength;

    if (!res || !name)
        return NULL;

    p = pstrbuf(&res->headers);
    end = p + pstrlen(&res->headers);
    nameLength = strlen(name);

    while (p && p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *colon = memchr(p, ':', (size_t)((eol ? eol : end) - p));
        pstring_t n;

        if (!eol || !colon)
            break;

        pstrwrapb(&n, (char *)p, (size_t)(colon - p), (size_t)(colon - p));
        if (pstrhttp__casecmp(&n, name, nameLength)) {
            const char *v = colon + 1, *ve = eol;

            while (v < ve && *v == ' ')
                v++;
            if (ve > v && ve[-1] == '\r')
                ve--;
            if (length)
                *length = (size_t)(ve - v);
            return v;
        }
        p = eol + 1;
    }

    return NULL;
}

PSTR_API void pstrhttp_response_free(struct pstrhttp_response *res) {
    if (!res)
        return;

    pstrfree(&res->headers);
    pstrfree(&res->body);
    memset(res, 0, sizeof(*res));
}
