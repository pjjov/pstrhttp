/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  In-process backend behind `pstrhttp_dispatch`. It is never selected by
    `pstrhttp_open`: contexts carry their own backend, so any open server,
    whatever its backend, can also dispatch requests in process. */

#include "backend/backend.h"
#include "core/ctx.h"
#include "core/server.h"
#include "http/response.h"
#include "http/stream.h"
#include "proto/syntax.h"

#include <errno.h>
#include <iter/mpsc.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/* One dispatched exchange, on the stack of `pstrhttp_dispatch`. */
struct conn {
    struct pstrhttp_response *out;
    bool sent;
    int error;
    pstrhttp_stream_t *stream; /** A streamed response to collect */

    /* `unpark` and `kick` may come from any thread: they post the
       connection to its own mailbox. Each comes exactly once per wait, so
       it is never posted twice. */
    mpsc_t mail;
    mpsc_node_t link;
};

typedef mpsc(struct conn, link) mailbox;

static mailbox mail(struct conn *c) { return (mailbox)&c->mail; }

/* Copies the response, with `resBody` as the body, and ends the
   exchange. */
static int respond(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    pstring_t headers = { 0 }, body = { 0 };
    size_t length = pstrlen(&ctx->resBody);
    int s = ctx->status, rc = 0;

    VECFOREACH(ctx->resHeaders, h) {
        if (!rc)
            rc = pstrfmt(&headers, "%P: %P\r\n", &h->name, &h->value);
    }

    /* Like a real server: HEAD announces the length of the GET body. */
    if (!rc && pstrhttp__status_has_body(s))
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

static int dispatch_send(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;

    /* `pstrhttp_dispatch` collects the stream into `resBody`, since a
       writer may still have to run on this thread (as a resumed step). */
    if (ctx->streaming) {
        c->stream = ctx->stream;
        return 0;
    }
    return respond(ctx);
}

/* Waits for `dispatch_wake`. */
static void wait_wake(struct conn *c) {
    /* NULL only if the system can't sleep. */
    while (!mpscrecv(mail(c)))
        pf_thrd_yield();
}

/* `unpark` and `kick`. The connection may be gone before this returns. */
static void dispatch_wake(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    mpscsend(mail(c), c);
}

/* Reads the whole stream into `resBody`, then responds. */
static void collect(pstrhttp_ctx_t *ctx, struct conn *c) {
    pstrhttp_stream_t *s = c->stream;
    char buf[4096];

    for (;;) {
        size_t n;
        int rc = pstrhttp__stream_pull(s, buf, sizeof(buf), &n);

        if (rc == PSTRHTTP__PULL_DATA) {
            if (pstrcatb(&ctx->resBody, buf, n)) {
                c->error = ENOMEM;
                pstrhttp__stream_close(s); /* We're awake: no wake-up */
            }
        } else if (rc == PSTRHTTP__PULL_WAIT) {
            /* Nothing to park: sleeping is waiting for the kick. */
            if (pstrhttp__stream_sleep(s))
                wait_wake(c);
        } else {
            break;
        }
    }

    c->stream = NULL;
    if (!c->error)
        respond(ctx);
    else {
        c->sent = true;
        pstrhttp__exchange_done(ctx);
    }
}

static int dispatch_park(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return 0;
}

/* Never the backend of a server, so it has no lifecycle, and nothing
   upgrades without CAP_WS. */
const struct pstrhttp__backend pstrhttp__backend_dispatch = {
    .name = "dispatch",
    .id = PSTRHTTP_BACKEND_AUTO,
    .caps = PSTRHTTP__CAP_SUSPEND | PSTRHTTP__CAP_STREAM,
    .send = dispatch_send,
    .park = dispatch_park,
    .unpark = dispatch_wake,
    .kick = dispatch_wake,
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
    mpscinit(struct conn, link, &c.mail);

    ctx = begin(srv, &c, req);
    if (!ctx)
        return errno;

    while (!c.sent) {
        if (pstrhttp__exchange_run(ctx) == PSTRHTTP__RUN_BODY) {
            if (!req->bodyLength
                || !pstrhttp__exchange_body(ctx, req->body, req->bodyLength))
                pstrhttp__exchange_body(ctx, NULL, 0);
            continue;
        }
        if (c.sent)
            break;
        if (c.stream) {
            collect(ctx, &c);
            break;
        }

        /* Parked: wait for `pstrhttp_resume`, from any thread. */
        wait_wake(&c);
    }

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

        n = pstrhttp__slice(p, (size_t)(colon - p));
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
