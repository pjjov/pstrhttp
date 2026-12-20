/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI backend: the FastCGI wire over the event loop of loop.c.

    Requests aren't multiplexed over a connection, which no web server
    does: a second one before the end of the first is refused
    (CANT_MPX_CONN) while reading that one, and waits in the input buffer
    afterwards. Web servers find out with GET_VALUES.

    The response is one STDOUT stream: each piece of it, starting with the
    head, is queued behind room for its record header, which is filled in
    once the length is known. Pieces are small enough for one record.

    When the web server aborts a request (or just closes the connection,
    as most do), the connection is closed, as if an HTTP client had left.
*/

#include "backend/backend.h"
#include "backend/loop.h"
#include "backend/net.h"
#include "core/ctx.h"
#include "core/server.h"
#include "http/response.h"
#include "proto/fcgi.h"
#include "proto/syntax.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/fs.h>
#include <errno.h>
#include <pstring/http/fastcgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** Room for variables that aren't headers, on top of `maxHeaders`. */
#define VARIABLES_EXTRA ((size_t)4 << 10)

/** Replies queued behind a request that is still arriving. */
#define REPLIES_MAX ((size_t)4 << 10)

_Static_assert(
    PSTRHTTP__FRAME_ROOM == PSTRHTTP__FCGI_HEADER,
    "record headers must fill the frame room"
);

/** The listening socket and who may connect to it. */
struct state {
    char *path;  /** To remove, or NULL */
    char *peers; /** `FCGI_WEB_SERVER_ADDRS`, or NULL */
};

/** `conn.proto`. */
struct fcgi_state {
    struct pstrhttp__fcgi_reader reader;
    unsigned id;
    bool open; /** From BEGIN_REQUEST to the END_REQUEST sent */
    bool keep; /** FCGI_KEEP_CONN */
    bool hasLength;
    uint64_t length; /** CONTENT_LENGTH, if `hasLength` */
    uint64_t received;
};

static struct fcgi_state *conn_state(const struct pstrhttp__conn *c) {
    return c->proto;
}

/** Variables of an exchange, in its arena. */
struct params {
    const char *data;
    size_t length;
};

PSTRHTTP_KEY(static, PARAMS_KEY, "FastCGI parameters");

/* ------------------------------------------------------------------------ */
/* Records                                                                  */
/* ------------------------------------------------------------------------ */

static bool put_record(
    struct pstrhttp__conn *c,
    int type,
    unsigned id,
    const char *data,
    size_t length
) {
    char header[PSTRHTTP__FCGI_HEADER];

    pstrhttp__fcgi_header(header, type, id, length);
    return pstrhttp__conn_append(c, header, sizeof(header))
        && pstrhttp__conn_append(c, data, length);
}

static bool end_request(struct pstrhttp__conn *c, unsigned id, int status) {
    char body[8] = { 0 };

    body[4] = (char)status;
    return put_record(c, PSTRHTTP__FCGI_END_REQUEST, id, body, sizeof(body));
}

/* Answers GET_VALUES: the variables asked for that exist. */
static bool get_values(
    struct pstrhttp__conn *c, const char *data, size_t length
) {
    bool mpxs = false, conns = false, reqs = false;
    char out[128], max[24];
    size_t limit = c->loop->srv->opt.limits.maxConnections, n = 0;
    pstring_t name, value;

    while (pstrhttp__fcgi_pair(&data, &length, &name, &value)) {
        mpxs |= pstrequals(&name, "FCGI_MPXS_CONNS", 0) == PSTRING_TRUE;
        conns |= pstrequals(&name, "FCGI_MAX_CONNS", 0) == PSTRING_TRUE;
        reqs |= pstrequals(&name, "FCGI_MAX_REQS", 0) == PSTRING_TRUE;
    }

    snprintf(max, sizeof(max), "%zu", limit);
    if (mpxs)
        n += pstrhttp__fcgi_put(out + n, "FCGI_MPXS_CONNS", "0");
    if (conns && limit)
        n += pstrhttp__fcgi_put(out + n, "FCGI_MAX_CONNS", max);
    if (reqs && limit)
        n += pstrhttp__fcgi_put(out + n, "FCGI_MAX_REQS", max);
    return put_record(c, PSTRHTTP__FCGI_GET_VALUES_RESULT, 0, out, n);
}

/* Handles records that belong to the connection, or to a request next to
   the current one (`busy`). Returns 1 if it did, 0 if the record is for
   the caller, or -1 to give up on the connection. */
static int side_record(
    struct pstrhttp__conn *c, bool busy, const char *data, size_t length
) {
    const struct pstrhttp__fcgi_reader *r = &conn_state(c)->reader;
    bool ok = true;

    if (r->id == 0) {
        char body[8] = { (char)r->type };

        if (r->type == PSTRHTTP__FCGI_GET_VALUES)
            ok = get_values(c, data, length);
        else
            ok = put_record(
                c, PSTRHTTP__FCGI_UNKNOWN_TYPE, 0, body, sizeof(body)
            );
    } else if (busy && r->id != conn_state(c)->id) {
        if (r->type == PSTRHTTP__FCGI_BEGIN_REQUEST)
            ok = end_request(c, r->id, PSTRHTTP__FCGI_CANT_MPX);
    } else {
        return 0;
    }
    return ok && pstrhttp__left(&c->out) <= REPLIES_MAX ? 1 : -1;
}

/* ------------------------------------------------------------------------ */
/* Requests                                                                 */
/* ------------------------------------------------------------------------ */

/* An address, or nothing: servers send words for UNIX sockets. */
static void remote_addr(pstring_t *out, const pstring_t *addr) {
    char text[64];
    unsigned char bin[16];

    *out = *addr;
    if (pstrlen(addr) < sizeof(text)) {
        memcpy(text, pstrbuf(addr), pstrlen(addr));
        text[pstrlen(addr)] = '\0';
        if (pf_inet_pton(AF_INET, text, bin) == 1
            || pf_inet_pton(AF_INET6, text, bin) == 1)
            return;
    }
    *out = pstrhttp__slice("", 0);
}

static bool keep_params(pstrhttp_ctx_t *ctx, const char *data, size_t length) {
    struct params *p = allocate(pstrhttp__ctx_arena(ctx), sizeof(*p));
    char *copy = allocate(pstrhttp__ctx_arena(ctx), length);

    if (!p || !copy)
        return false;
    memcpy(copy, data, length);
    p->data = copy;
    p->length = length;
    return pstrhttp_ctx_set(ctx, &PARAMS_KEY, p) == 0;
}

/* Starts the exchange of the parsed request. Returns NULL if it can't. */
static pstrhttp_ctx_t *begin(
    struct pstrhttp__conn *c,
    const struct pstrhttp__fcgi_request *req,
    const char *params,
    size_t length
) {
    struct pstrhttp__request q = { 0 };
    pstrhttp_ctx_t *ctx;

    q.method = req->method;
    q.target = req->target;
    q.headerNames = req->names;
    q.headerValues = req->values;
    q.headerCount = req->count;
    q.secure = req->secure;
    remote_addr(&q.remoteAddr, &req->remoteAddr);

    ctx = pstrhttp__exchange_begin(
        c->loop->srv, &pstrhttp__backend_fastcgi, c, &q
    );
    if (ctx && !keep_params(ctx, params, length)) {
        pstrhttp__exchange_done(ctx);
        return NULL;
    }
    return ctx;
}

/* Takes the end of an empty body if it is here already, as it mostly is:
   then nothing is unread after the response. */
static void skip_empty_body(struct pstrhttp__conn *c) {
    struct pstrhttp__fcgi_reader r = conn_state(c)->reader;
    const char *data;
    size_t used, n;

    if (pstrhttp__fcgi_next(
            &r, c->in.data + c->in.pos, pstrhttp__left(&c->in), &used, &data, &n
        ) == PSTRHTTP__FCGI_RECORD
        && r.type == PSTRHTTP__FCGI_STDIN && r.id == conn_state(c)->id && !n) {
        conn_state(c)->reader = r;
        c->in.pos += used;
        c->bodyDone = true;
    }
}

/* All variables have arrived. */
static bool request(struct pstrhttp__conn *c) {
    struct pstrhttp__fcgi_request *req = c->loop->scratch;
    size_t length = pstrhttp__left(&c->extra);
    const char *params;
    int rc;

    pstrhttp__conn_timer_off(c);
    c->partial = false;
    if (!pstrhttp__reserve(
            c->loop->srv, &c->extra, PSTRHTTP__FCGI_TEXT(length)
        )) {
        pstrhttp__conn_refuse(c, 503);
        return true;
    }

    params = c->extra.data + c->extra.pos;
    c->extra.pos = c->extra.length = 0; /* Still valid until the next one */
    rc = pstrhttp__fcgi_parse(req, params, length, c->extra.data + length);
    if (rc) {
        pstrhttp__conn_refuse(c, rc);
        return true;
    }

    c->keepAlive = conn_state(c)->keep;
    c->expect = false;
    c->unsized = true; /* Until the empty record */
    c->bodyDone = false;
    conn_state(c)->hasLength = req->hasLength;
    conn_state(c)->length = req->length;
    conn_state(c)->received = 0;
    if (pstrhttp__left(&c->in))
        skip_empty_body(c);

    c->ctx = begin(c, req, params, length);
    if (!c->ctx) {
        pstrhttp__conn_refuse(c, 503);
        return true;
    }
    return pstrhttp__conn_run(c);
}

/* Ends a request that never became one. The connection goes on if the web
   server wants to keep it. */
static bool turn_down(struct pstrhttp__conn *c, int status, bool keep) {
    c->partial = conn_state(c)->open = false;
    if (!end_request(c, conn_state(c)->id, status)) {
        pstrhttp__conn_close(c);
        return false;
    }
    if (keep)
        return true;

    /* Like the end of a response. */
    c->keepAlive = c->bodyDone = false;
    c->state = PSTRHTTP__CONN_WRITE;
    return true;
}

/* BEGIN_REQUEST. Returns false if the connection was closed. */
static bool begin_request(
    struct pstrhttp__conn *c, unsigned id, const char *data
) {
    struct fcgi_state *s = conn_state(c);

    c->fresh = false;
    s->id = id;
    s->keep = data[2] & PSTRHTTP__FCGI_KEEP_CONN;
    if (data[0] || data[1] != PSTRHTTP__FCGI_RESPONDER)
        return turn_down(c, PSTRHTTP__FCGI_UNKNOWN_ROLE, s->keep);

    s->open = c->partial = true;
    c->extra.pos = c->extra.length = 0;
    return true;
}

/* Keeps a piece of the variables. False without memory. */
static bool add_params(struct pstrhttp__conn *c, const char *data, size_t n) {
    if (!pstrhttp__reserve(c->loop->srv, &c->extra, n))
        return false;
    memcpy(c->extra.data + c->extra.length, data, n);
    c->extra.length += n;
    return true;
}

static bool fcgi_head(struct pstrhttp__conn *c) {
    struct pstrhttp__fcgi_reader *r = &conn_state(c)->reader;
    const size_t max = c->loop->maxHeaders + VARIABLES_EXTRA;

    while (c->state == PSTRHTTP__CONN_HEAD) {
        const char *data;
        size_t used, n;
        int rc = pstrhttp__fcgi_next(
            r, c->in.data + c->in.pos, pstrhttp__left(&c->in), &used, &data, &n
        );

        c->in.pos += used;
        if (rc == PSTRHTTP__FCGI_MORE)
            return false;
        if (rc)
            goto broken;

        rc = side_record(c, conn_state(c)->open, data, n);
        if (rc < 0)
            goto broken;
        if (rc)
            continue;

        if (!conn_state(c)->open) {
            /* Anything else is left over from an earlier request. */
            if (r->type != PSTRHTTP__FCGI_BEGIN_REQUEST)
                continue;
            if (n < 8)
                goto broken;
            if (!begin_request(c, r->id, data))
                return false;
            continue;
        }

        switch (r->type) {
        case PSTRHTTP__FCGI_PARAMS:
            if (!n)
                return request(c);
            if (n > max - pstrhttp__left(&c->extra)) {
                pstrhttp__conn_timer_off(c);
                c->partial = false;
                pstrhttp__conn_refuse(c, 431);
                return true;
            }
            if (!add_params(c, data, n))
                goto broken;
            break;
        case PSTRHTTP__FCGI_ABORT_REQUEST:
            if (!turn_down(c, PSTRHTTP__FCGI_COMPLETE, conn_state(c)->keep))
                return false;
            break;
        default:
            goto broken; /* A second BEGIN_REQUEST, or a body too early */
        }
    }
    return true;

broken:
    pstrhttp__conn_close(c);
    return false;
}

/* STDIN: `length` bytes of the body, 0 at its end. Returns 0, or 400 if
   it isn't what CONTENT_LENGTH says: cut short, when not aborted properly,
   or too long. */
static int body_data(struct pstrhttp__conn *c, size_t length, bool draining) {
    struct fcgi_state *s = conn_state(c);

    s->received += length;
    c->bodyDone = !length;
    if (!s->hasLength || draining)
        return 0;
    if (c->bodyDone ? s->received != s->length : s->received > s->length)
        return 400;
    return 0;
}

static int fcgi_body(
    struct pstrhttp__conn *c, const char **data, size_t *length
) {
    bool draining = c->state == PSTRHTTP__CONN_DRAIN;

    while (pstrhttp__left(&c->in)) {
        struct pstrhttp__fcgi_reader before = conn_state(c)->reader;
        struct pstrhttp__fcgi_reader *r = &conn_state(c)->reader;
        size_t used;
        int rc = pstrhttp__fcgi_next(
            r,
            c->in.data + c->in.pos,
            pstrhttp__left(&c->in),
            &used,
            data,
            length
        );

        if (rc == PSTRHTTP__FCGI_RECORD && draining
            && r->type == PSTRHTTP__FCGI_BEGIN_REQUEST && r->id) {
            /* The web server has the response, so it may leave out the
               rest of the body and start the next request. */
            *r = before;
            *length = 0;
            c->bodyDone = true;
            return 0;
        }

        c->in.pos += used;
        if (rc == PSTRHTTP__FCGI_MORE)
            return PSTRHTTP__WIRE_MORE;
        if (rc)
            return PSTRHTTP__WIRE_GONE;

        rc = side_record(c, true, *data, *length);
        if (rc < 0)
            return PSTRHTTP__WIRE_GONE;
        if (rc)
            continue;

        switch (r->type) {
        case PSTRHTTP__FCGI_STDIN:
            return body_data(c, *length, draining);
        case PSTRHTTP__FCGI_ABORT_REQUEST:
            if (!draining)
                return PSTRHTTP__WIRE_GONE;
            break;
        case PSTRHTTP__FCGI_DATA:
            break;
        default:
            return PSTRHTTP__WIRE_GONE;
        }
    }
    return PSTRHTTP__WIRE_MORE;
}

/* Looks for ABORT_REQUEST behind a body that nobody reads yet. */
static bool fcgi_aborted(struct pstrhttp__conn *c) {
    struct pstrhttp__fcgi_reader r = conn_state(c)->reader;
    const char *in = c->in.data + c->in.pos, *data;
    size_t left = pstrhttp__left(&c->in), used, n;

    while (left) {
        int rc = pstrhttp__fcgi_next(&r, in, left, &used, &data, &n);

        if (rc == PSTRHTTP__FCGI_MORE)
            return false;
        if (rc)
            return true;
        if (r.type == PSTRHTTP__FCGI_ABORT_REQUEST && r.id == conn_state(c)->id)
            return true;
        in += used;
        left -= used;
    }
    return false;
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

static bool fcgi_frame(struct pstrhttp__conn *c, size_t n) {
    if (n > PSTRHTTP__FCGI_CONTENT_MAX)
        return false;
    pstrhttp__fcgi_header(
        c->out.data + c->out.length - n - PSTRHTTP__FCGI_HEADER,
        PSTRHTTP__FCGI_STDOUT,
        conn_state(c)->id,
        n
    );
    return true;
}

static bool fcgi_finish(struct pstrhttp__conn *c) {
    conn_state(c)->open = false;
    return put_record(c, PSTRHTTP__FCGI_STDOUT, conn_state(c)->id, NULL, 0)
        && end_request(c, conn_state(c)->id, PSTRHTTP__FCGI_COMPLETE);
}

/* Starts a piece of STDOUT, for `frame`. `*start` is relative, as the
   buffer may move. */
static bool open_frame(struct pstrhttp__conn *c, size_t *start) {
    static const char room[PSTRHTTP__FCGI_HEADER] = { 0 };

    if (!pstrhttp__conn_append(c, room, sizeof(room)))
        return false;
    *start = pstrhttp__left(&c->out);
    return true;
}

static bool status_line(struct pstrhttp__conn *c, int status) {
    return pstrhttp__conn_printf(
        c, "Status: %d %s\r\n", status, pstrhttp__reason(status)
    );
}

static bool fcgi_response(struct pstrhttp__conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;
    size_t start;

    c->keepAlive = pstrhttp__conn_reusable(c);
    c->framed = true;

    if (!open_frame(c, &start) || !status_line(c, ctx->status))
        return false;
    VECFOREACH(ctx->resHeaders, h) {
        /* Between client and web server, which has its own idea. */
        if (!pstrhttp__casecmp(&h->name, "Connection", 10)
            && !pstrhttp__conn_field(c, h))
            return false;
    }
    if (!pstrhttp__conn_length(c) || !pstrhttp__conn_append(c, "\r\n", 2))
        return false;
    if (fcgi_frame(c, pstrhttp__left(&c->out) - start))
        return true;
    pstrhttp_log(
        ctx, PSTRHTTP_LOG_ERROR, "the response headers are over 64 KiB"
    );
    return false;
}

static bool fcgi_refusal(struct pstrhttp__conn *c, int status) {
    const char *reason = pstrhttp__reason(status);
    size_t start;

    return conn_state(c)->open && open_frame(c, &start)
        && status_line(c, status)
        && pstrhttp__conn_string(
               c, "Content-Type: text/plain; charset=utf-8\r\n"
        )
        && pstrhttp__conn_printf(
               c, "Content-Length: %zu\r\n\r\n%s", strlen(reason), reason
        )
        && fcgi_frame(c, pstrhttp__left(&c->out) - start) && fcgi_finish(c);
}

/* ------------------------------------------------------------------------ */
/* Listening                                                                */
/* ------------------------------------------------------------------------ */

/* `FCGI_WEB_SERVER_ADDRS` is a list of addresses. */
static bool fcgi_admit(pstrhttp_t *srv, const pf_sockaddr_t *peer) {
    const struct state *st = pstrhttp__loops_data(srv);
    const char *p = st->peers;
    char address[48];
    size_t length;

    pstrhttp__address_text(&peer->u.sa, address, sizeof(address));
    length = strlen(address);
    if (!p || !length)
        return true; /* Everyone, or a UNIX socket */

    for (;;) {
        size_t n;

        p += strspn(p, ", ");
        n = strcspn(p, ", ");
        if (!n)
            break;
        if (n == length && memcmp(p, address, n) == 0)
            return true;
        p += n;
    }
    pstrhttp__log(
        srv,
        PSTRHTTP_LOG_WARN,
        "fastcgi: refused a connection from %s, which isn't in "
        "FCGI_WEB_SERVER_ADDRS",
        address
    );
    return false;
}

/* Whether standard input is a listening socket. */
static bool inherited(void) {
#ifdef _WIN32
    return false;
#else
    pf_sockaddr_t addr;

    return pf_getsockname((pf_socket_t)0, &addr) == 0
        && pf_getpeername((pf_socket_t)0, &addr) == PF_ENOTCONN;
#endif
}

static int listen_unix(
    pstrhttp_t *srv, const char *path, int backlog, pf_socket_t *sock
) {
    int rc = pf_unix_listen(sock, path, backlog);
    pf_stat_t info;

    if (rc == PF_EADDRINUSE && path[0] != '@' && pf_lstat(path, &info) == 0
        && info.type == PF_FILE_SOCKET) {
        /* Left behind by a server that is gone? */
        pf_socket_t probe;

        rc = pf_unix_connect(&probe, path);
        if (!rc)
            pf_socket_close(probe);
        if (rc == PF_ECONNREFUSED && pf_unlink(path) == 0)
            rc = pf_unix_listen(sock, path, backlog);
        else
            rc = PF_EADDRINUSE;
    }
    if (!rc)
        return 0;
    pstrhttp__log(
        srv, PSTRHTTP_LOG_ERROR, "can't listen on %s: %s", path, pf_strerror(rc)
    );
    return pstrhttp__errno(rc);
}

static char *copy_string(pstrhttp_t *srv, const char *s) {
    size_t size = strlen(s) + 1;
    char *copy = pstrhttp__alloc(srv, size);

    if (copy)
        memcpy(copy, s, size);
    return copy;
}

static void free_string(pstrhttp_t *srv, char *s) {
    if (s)
        pstrhttp__free(srv, s, strlen(s) + 1);
}

static void free_state(pstrhttp_t *srv, struct state *st) {
    if (st->path && st->path[0] != '@')
        pf_unlink(st->path);
    free_string(srv, st->path);
    free_string(srv, st->peers);
    pstrhttp__free(srv, st, sizeof(*st));
}

/* ------------------------------------------------------------------------ */
/* Backend                                                                  */
/* ------------------------------------------------------------------------ */

static const struct pstrhttp__wire wire = {
    .scratchSize = sizeof(struct pstrhttp__fcgi_request),
    .admit = fcgi_admit,
    .stateSize = sizeof(struct fcgi_state),
    .head = fcgi_head,
    .body = fcgi_body,
    .aborted = fcgi_aborted,
    .response = fcgi_response,
    .refusal = fcgi_refusal,
    .frame = fcgi_frame,
    .finish = fcgi_finish,
};

static int fastcgi_create(pstrhttp_t *srv) {
    const struct pstrhttp_fastcgi_opt *opt = srv->opt.backendOptions;
    const char *peers = getenv("FCGI_WEB_SERVER_ADDRS");
    struct state *st = pstrhttp__alloc(srv, sizeof(*st));
    pf_socket_t sock = PF_SOCKET_INVALID;
    bool owned = false;
    int port = 0, rc = ENOMEM;

    if (!st)
        return ENOMEM;
    if (peers && peers[0]) {
        st->peers = copy_string(srv, peers);
        if (!st->peers)
            goto fail;
    }

    if (opt && opt->path && !(srv->opt.flags & PSTRHTTP_OPT_SOCKET)) {
        char *path = copy_string(srv, opt->path);

        if (!path)
            goto fail;
        rc = listen_unix(srv, path, opt->backlog, &sock);
        if (rc) {
            free_string(srv, path); /* Not ours to remove */
            goto fail;
        }
        st->path = path;
        owned = true;
    } else if (!(srv->opt.flags & PSTRHTTP_OPT_SOCKET) && inherited()) {
        sock = (pf_socket_t)0;
    } else {
        rc = pstrhttp__listen(srv, &sock, &owned, &port);
        if (rc) {
            if (owned)
                pf_socket_close(sock);
            goto fail;
        }
    }

    rc = pstrhttp__loops_create(srv, &wire, sock, owned, port, st);
    if (!rc)
        return 0;

fail:
    free_state(srv, st);
    return rc;
}

static void fastcgi_destroy(pstrhttp_t *srv) {
    struct state *st = pstrhttp__loops_data(srv);

    pstrhttp__loops_destroy(srv);
    if (st)
        free_state(srv, st);
}

const struct pstrhttp__backend pstrhttp__backend_fastcgi = {
    .name = "fastcgi",
    .id = PSTRHTTP_BACKEND_FASTCGI,
    .caps = PSTRHTTP__CAP_SUSPEND | PSTRHTTP__CAP_SOCKET | PSTRHTTP__CAP_FD
        | PSTRHTTP__CAP_STREAM,
    .create = fastcgi_create,
    PSTRHTTP__LOOP_BACKEND(fastcgi_destroy),
};

PSTR_API const pstring_t *pstrhttp_fastcgi_param(
    pstrhttp_ctx_t *ctx, const char *name
) {
    const struct params *p = name ? pstrhttp_get(ctx, &PARAMS_KEY) : NULL;
    pstring_t n, v, *found = NULL;
    const char *data;
    size_t left;

    if (!p)
        return NULL;
    data = p->data;
    left = p->length;
    while (pstrhttp__fcgi_pair(&data, &left, &n, &v)) {
        if (pstrlen(&n) != strlen(name)
            || memcmp(pstrbuf(&n), name, pstrlen(&n)) != 0)
            continue;
        if (!found)
            found = allocate(pstrhttp__ctx_arena(ctx), sizeof(*found));
        if (!found)
            return NULL;
        *found = v; /* The last one counts, as in `pstrhttp__fcgi_parse` */
    }
    return found;
}
