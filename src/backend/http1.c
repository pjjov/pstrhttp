/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in HTTP/1.1 backend: the HTTP/1.1 wire over the event loop of
    loop.c.

    Requests that can't be parsed never become exchanges: they get a plain
    error and the connection is closed, as nobody knows where the next one
    starts. Pipelined requests wait in the input buffer until the response
    before them is written.
*/

#include "backend/backend.h"
#include "backend/loop.h"
#include "backend/net.h"
#include "core/ctx.h"
#include "core/server.h"
#include "http/file.h"
#include "http/response.h"
#include "proto/h1.h"
#include "proto/syntax.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

struct scratch {
    time_t dateTime;
    char date[64];
    struct pstrhttp__h1_request request; /** Large */
};

static const char *http_date(struct pstrhttp__conn *c) {
    struct scratch *s = c->loop->scratch;
    time_t now = time(NULL);

    if (now != s->dateTime) {
        s->dateTime = now;
        pstrhttp__http_date(now, s->date);
    }
    return s->date;
}

/** `conn.proto`. */
struct h1_state {
    struct pstrhttp__h1_scan scan;
    struct pstrhttp__h1_chunked decoder;
    int minor;
};

static struct h1_state *state(const struct pstrhttp__conn *c) {
    return c->proto;
}

static void h1_init(struct pstrhttp__conn *c) {
    pstrhttp__h1_scan_init(&state(c)->scan, c->loop->maxHeaders);
}

/* ------------------------------------------------------------------------ */
/* Requests                                                                 */
/* ------------------------------------------------------------------------ */

/* Starts the exchange of the parsed request. Returns NULL if it can't. */
static pstrhttp_ctx_t *begin(
    struct pstrhttp__conn *c, const struct pstrhttp__h1_request *req
) {
    struct pstrhttp__request q = { 0 };

    q.method = req->method;
    q.target = req->target;
    q.headerNames = req->names;
    q.headerValues = req->values;
    q.headerCount = req->count;
    pstrwrap(&q.remoteAddr, c->address, 0, 0);
    return pstrhttp__exchange_begin(
        c->loop->srv, &pstrhttp__backend_http1, c, &q
    );
}

static bool h1_head(struct pstrhttp__conn *c) {
    struct scratch *scratch = c->loop->scratch;
    struct pstrhttp__h1_request *req = &scratch->request;
    struct pstrhttp__h1_scan *scan = &state(c)->scan;
    char *head = c->in.data + c->in.pos;
    int rc = pstrhttp__h1_scan(scan, head, pstrhttp__left(&c->in));

    if (rc == PSTRHTTP__H1_MORE)
        return false;
    pstrhttp__conn_timer_off(c);
    c->fresh = false;
    if (!rc)
        rc = pstrhttp__h1_parse(
            req, head + scan->start, scan->pos - scan->start
        );
    if (rc) {
        pstrhttp__conn_refuse(c, rc);
        return true;
    }

    state(c)->minor = req->minor;
    c->keepAlive = req->keepAlive;
    c->expect = req->expect;
    c->unsized = req->chunked;
    c->bodyLeft = req->hasLength ? req->length : 0;
    c->bodyDone = !c->unsized && !c->bodyLeft;
    memset(&state(c)->decoder, 0, sizeof(state(c)->decoder));
    if (c->bodyDone)
        c->expect = false;

    /* The exchange copies the request. */
    c->ctx = begin(c, req);
    c->in.pos += scan->pos;
    pstrhttp__h1_scan_init(scan, c->loop->maxHeaders);
    if (!c->ctx) {
        pstrhttp__conn_refuse(c, 503);
        return true;
    }
    return pstrhttp__conn_run(c);
}

static int h1_body(
    struct pstrhttp__conn *c, const char **data, size_t *length
) {
    const char *in = c->in.data + c->in.pos;
    size_t n = pstrhttp__left(&c->in), used;
    int rc;

    if (c->unsized) {
        rc = pstrhttp__h1_chunked_next(
            &state(c)->decoder, in, n, &used, data, length
        );
        c->in.pos += used;
        c->bodyDone = rc == PSTRHTTP__H1_DONE;
        return rc > 0 ? rc : 0;
    }

    if (n > c->bodyLeft)
        n = (size_t)c->bodyLeft;
    *data = in;
    *length = n;
    c->in.pos += n;
    c->bodyLeft -= n;
    c->bodyDone = !c->bodyLeft;
    return 0;
}

static bool h1_interim(struct pstrhttp__conn *c) {
    return pstrhttp__conn_string(c, "HTTP/1.1 100 Continue\r\n\r\n");
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

static bool status_line(struct pstrhttp__conn *c, int status) {
    return pstrhttp__conn_printf(
        c, "HTTP/1.1 %d %s\r\n", status, pstrhttp__reason(status)
    );
}

static bool is_header(const pstrhttp__header *h, const char *name) {
    return pstrhttp__casecmp(&h->name, name, strlen(name));
}

/* True if a `Connection` field has the option `close`. */
static bool has_close(const pstring_t *value) {
    const char *p = pstrbuf(value), *end = p + pstrlen(value);
    pstring_t option;

    while (pstrhttp__next_item(&p, end, &option)) {
        if (pstrhttp__casecmp(&option, "close", 5))
            return true;
    }
    return false;
}

static bool h1_response(struct pstrhttp__conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;
    int status = ctx->status, minor = state(c)->minor;
    bool body = pstrhttp__response_has_body(ctx);
    bool date = false, closes = false;

    /* 1.0 clients don't know chunks: such a stream ends with the
       connection. */
    c->framed = ctx->streaming && body && minor;
    if (ctx->streaming && body && !minor)
        c->keepAlive = false;

    VECFOREACH(ctx->resHeaders, h) {
        if (is_header(h, "Connection"))
            closes |= has_close(&h->value);
        else if (is_header(h, "Date"))
            date = true;
    }
    c->keepAlive = !closes && pstrhttp__conn_reusable(c);

    if (!status_line(c, status))
        return false;
    if (!date && !pstrhttp__conn_printf(c, "Date: %s\r\n", http_date(c)))
        return false;
    VECFOREACH(ctx->resHeaders, h) {
        if (!pstrhttp__conn_field(c, h))
            return false;
    }

    if (!c->keepAlive) {
        if (!closes && !pstrhttp__conn_string(c, "Connection: close\r\n"))
            return false;
    } else if (
        !minor && !pstrhttp__conn_string(c, "Connection: keep-alive\r\n")
    ) {
        return false;
    }

    /* HEAD responses announce the body of GET. */
    if (ctx->streaming && minor && pstrhttp__status_has_body(status)
        && !pstrhttp__conn_string(c, "Transfer-Encoding: chunked\r\n"))
        return false;
    return pstrhttp__conn_length(c) && pstrhttp__conn_append(c, "\r\n", 2);
}

static bool h1_refusal(struct pstrhttp__conn *c, int status) {
    const char *reason = pstrhttp__reason(status);

    return status_line(c, status)
        && pstrhttp__conn_printf(
               c,
               "Date: %s\r\nContent-Type: text/plain; charset=utf-8\r\n",
               http_date(c)
        )
        && pstrhttp__conn_printf(
               c,
               "Content-Length: %zu\r\nConnection: close\r\n\r\n",
               strlen(reason)
        )
        && pstrhttp__conn_string(c, reason);
}

/* A chunk; only streams have them. */
static bool h1_frame(struct pstrhttp__conn *c, size_t n) {
    char size[PSTRHTTP__FRAME_ROOM + 1];
    size_t k = (size_t)snprintf(size, sizeof(size), "%zx\r\n", n);

    c->out.pos = c->out.length - n - k;
    memcpy(c->out.data + c->out.pos, size, k);
    return pstrhttp__conn_append(c, "\r\n", 2);
}

static bool h1_finish(struct pstrhttp__conn *c) {
    return pstrhttp__conn_append(c, "0\r\n\r\n", 5);
}

static int http1_upgrade(pstrhttp_ctx_t *ctx) {
    struct pstrhttp__conn *c = ctx->conn;
    bool ok = status_line(c, 101);

    VECFOREACH(ctx->resHeaders, h) { ok = ok && pstrhttp__conn_field(c, h); }
    if (ok && pstrhttp__conn_append(c, "\r\n", 2)) {
        c->state = PSTRHTTP__CONN_UPGRADE;
        return 0;
    }

    c->ctx = NULL;
    c->state = PSTRHTTP__CONN_FAILED;
    pstrhttp__exchange_done(ctx);
    return ENOMEM;
}

/* ------------------------------------------------------------------------ */
/* Backend                                                                  */
/* ------------------------------------------------------------------------ */

static const struct pstrhttp__wire wire = {
    .scratchSize = sizeof(struct scratch),
    .direct = true,
    .stateSize = sizeof(struct h1_state),
    .init = h1_init,
    .head = h1_head,
    .body = h1_body,
    .interim = h1_interim,
    .response = h1_response,
    .refusal = h1_refusal,
    .frame = h1_frame,
    .finish = h1_finish,
};

static int http1_create(pstrhttp_t *srv) {
    pf_socket_t sock = PF_SOCKET_INVALID;
    bool owned = false;
    int port = 0;
    int rc = pstrhttp__listen(srv, &sock, &owned, &port);

    if (rc) {
        if (owned)
            pf_socket_close(sock);
        return rc;
    }
    return pstrhttp__loops_create(srv, &wire, sock, owned, port, NULL);
}

const struct pstrhttp__backend pstrhttp__backend_http1 = {
    .name = "http1",
    .id = PSTRHTTP_BACKEND_HTTP1,
    .caps = PSTRHTTP__CAP_SUSPEND | PSTRHTTP__CAP_SOCKET | PSTRHTTP__CAP_FD
        | PSTRHTTP__CAP_STREAM | PSTRHTTP__CAP_WS,
    .create = http1_create,
    .upgrade = http1_upgrade,
    PSTRHTTP__LOOP_BACKEND(pstrhttp__loops_destroy),
};
