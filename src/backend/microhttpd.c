/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libmicrohttpd backend.

    The listening socket is bound in `create`, so `pstrhttp_port` works
    before serving, and handed to the daemon, which starts in `run` or
    `start` with its own polling thread (or a pool with `ioThreads > 1`).
    `run` then waits on the calling thread for `stop`, which writes a byte
    to a socket pair: that is async-signal-safe. Shutdown stops accepting
    (`MHD_quiesce_daemon`), waits for exchanges inside the pipeline or
    parked to finish, and stops the daemon: libmicrohttpd aborts the
    process if a suspended connection is left when it stops. Past the
    stop timeout, parked exchanges are cancelled (see
    `pstrhttp__exchange_cancel`) and their connections resumed only to
    be closed; steps still running, on a worker or not, are waited for.

    One request goes through these calls of the access handler (see the
    exchange contract in backend.h):

    - The URI log callback copies the raw request target into a `req`,
      which becomes the request's `req_cls` and is freed by the
      completion callback.
    - First call (state HEADERS_PROCESSED, no data): begin the exchange
      and run it, until it parks, needs the body (RUN_BODY: return
      without a response) or sends. After `MHD_resume_connection`
      libmicrohttpd calls again in the same state, so a parked exchange
      never sees body data before RUN_BODY.
      A response queued in this state is "early": libmicrohttpd skips the
      body and closes the connection afterwards. That is right when a
      body was never read, but a request without one keeps the
      connection, so its response is held for the final call, which
      follows at once.
    - Calls with data: `pstrhttp__exchange_body`. libmicrohttpd can't
      queue a response while the body is arriving, so after a body error
      the rest is discarded, or the connection closed past a limit.
    - Final call (FULL_REQ_RECEIVED, no data): end the body and run the
      exchange again, which queues the response or parks; or queue the
      held response.

    A WebSocket handshake ends with a 101 made by
    `MHD_create_response_for_upgrade`, held for the final call like any
    response without a body. Once it is written, libmicrohttpd calls
    `on_upgrade` with the socket, which goes to the WebSocket thread
    (ws.c); that thread ends the exchange, and its release closes the
    connection with `MHD_UPGRADE_ACTION_CLOSE`, after which libmicrohttpd
    calls `completed`. The connection is busy from the 101 until the
    release (or until `completed`, if the 101 never went out), since
    libmicrohttpd must not stop with upgraded connections open. Shutdown
    sends WebSocket clients a going-away close first, and drops them at
    the stop timeout.

    A streamed response is a callback response (chunked with HTTP/1.1)
    that outlives the exchange: the content reader pulls from the stream
    and, when it is empty, suspends the connection and then goes to
    sleep (see stream.c); `kick` resumes it. The stream counts as busy
    until libmicrohttpd frees the response, which ends the exchange. Past
    the stop timeout, shutdown closes the streams, resuming sleeping
    ones, and the readers end them with an error.
*/

#include "backend.h"

#include <pstring/http/microhttpd.h>

#include <cpolyfill/errno.h>
#include <cpolyfill/io.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/list.h>
#include <microhttpd.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** Default inactivity timeout of a connection, in seconds. */
#define DEFAULT_TIMEOUT 60

/** Connection memory (request line, headers, buffers) on top of
    `maxHeaders`, and the minimum, which is libmicrohttpd's default. */
#define MEMORY_EXTRA ((size_t)16 << 10)
#define MEMORY_MIN ((size_t)32 << 10)
#define DEFAULT_MAX_HEADERS ((size_t)16 << 10)

/** Body bytes read and dropped after a failure before the connection is
    closed instead. */
#define DISCARD_MAX ((size_t)64 << 10)

/** Longest wait of shutdown between two looks at the stop timeout, in
    milliseconds: a later `pstrhttp_stop` may have shortened it. */
#define SHUTDOWN_TICK 20

/** Daemon options set here, with room for the user's array. */
#define OPTION_MAX 16

/** State of the server, `srv->backendData`. */
struct mhd {
    pstrhttp_t *srv;
    struct MHD_Daemon *daemon; /** While serving */
    unsigned flags;            /** `MHD_FLAG` given to the daemon */
    struct MHD_OptionItem options[OPTION_MAX];
    bool tls;

    pf_socket_t listen;
    bool ownsListen; /** False with `PSTRHTTP_OPT_SOCKET` */
    int port;

    /* PEM files for TLS, from pf_read_file. */
    void *cert, *key;
    size_t certSize, keySize;

    /** `stop` writes to wake[1], the serving thread reads wake[0]. */
    pf_socket_t wake[2];

    /** Exchanges inside `exchange_run` or parked, and whether shutdown
        has begun: then no exchange may start running again. */
    pf_mtx_t lock;
    pf_cnd_t idle;
    size_t busy;
    bool closing;
    list_t parked;  /** `struct req` in REQ_PARKED, under `lock` */
    list_t streams; /** `struct sresp` of live streams, under `lock` */

    pf_thrd_t thread; /** Waits for `stop` after `start` */
    bool hasThread;
};

/** Progress of one request, see the overview. */
enum req_state {
    REQ_NEW,     /** The access handler wasn't called yet */
    REQ_RUN,     /** The pipeline runs, or waits for the final call */
    REQ_PARKED,  /** Suspended until `unpark`, or cancelled */
    REQ_READING, /** Data calls go to `exchange_body` */
    REQ_DISCARD, /** The body failed: data calls are dropped */
    REQ_HELD,    /** The response waits for the final call, `ctx` is gone */
    REQ_SENT,    /** The response is queued, `ctx` is gone */
    REQ_FAILED,  /** No response: the handler closes the connection */
};

/** One request, the `req_cls` of libmicrohttpd. */
struct req {
    struct mhd *m;
    struct MHD_Connection *connection;
    pstrhttp_ctx_t *ctx; /** NULL before begin and after the response */
    enum req_state state;
    bool busy;        /** Counted in `m->busy` */
    list_node_t link; /** In `m->parked`, under `m->lock` */
    bool cancelled;   /** Set by shutdown, under `m->lock` */
    bool bodyRead;    /** RUN_BODY was returned: the final call is next */
    struct MHD_Response *held; /** In REQ_HELD */
    unsigned heldStatus;
    size_t discarded;
    /** A 101 is held or queued: the exchange waits for `on_upgrade`.
        Counted in `m->busy` until the release, or `completed`. */
    pstrhttp_ctx_t *upgrading;
    bool upgraded; /** `on_upgrade` ran: `urh` is set */
    struct MHD_UpgradeResponseHandle *urh;
    size_t size;      /** Of this allocation */
    size_t uriLength; /** The raw target follows the struct */
};

typedef list(struct req, link) req_list;

static req_list parked(struct mhd *m) { return (req_list)&m->parked; }

/** A streamed response, in the context's arena. */
struct sresp {
    struct mhd *m;
    pstrhttp_ctx_t *ctx;
    pstrhttp_stream_t *stream;
    struct MHD_Connection *connection;
    list_node_t link; /** In `m->streams` */
    list_node_t wake; /** Briefly, in shutdown's list to resume */
};

typedef list(struct sresp, link) stream_list;
typedef list(struct sresp, wake) wake_list;

static stream_list streams(struct mhd *m) { return (stream_list)&m->streams; }

static char *req_uri(struct req *r) { return (char *)(r + 1); }

static int pf_errno(int code) { return code ? pf_error_to_errno(code) : 0; }

/* ------------------------------------------------------------------------ */
/* Busy exchanges                                                           */
/* ------------------------------------------------------------------------ */

/* Counts `r` as running the pipeline. Fails once shutdown began. */
static bool busy_enter(struct req *r) {
    struct mhd *m = r->m;
    bool ok;

    if (r->busy)
        return true;

    pf_mtx_lock(&m->lock);
    ok = !m->closing;
    if (ok)
        m->busy++;
    pf_mtx_unlock(&m->lock);

    r->busy = ok;
    return ok;
}

static void busy_leave(struct req *r) {
    struct mhd *m = r->m;

    if (!r->busy)
        return;

    r->busy = false;
    pf_mtx_lock(&m->lock);
    if (--m->busy == 0)
        pf_cnd_broadcast(&m->idle);
    pf_mtx_unlock(&m->lock);
}

/* Ends the busy count of an upgrade (see `mhd_upgrade`). */
static void upgrade_leave(struct mhd *m) {
    pf_mtx_lock(&m->lock);
    if (--m->busy == 0)
        pf_cnd_broadcast(&m->idle);
    pf_mtx_unlock(&m->lock);
}

/* ------------------------------------------------------------------------ */
/* Exchanges                                                                */
/* ------------------------------------------------------------------------ */

/* Writes the client address, without the port; IPv4-mapped IPv6
   addresses (dual stack) as plain IPv4. */
static void client_address(struct MHD_Connection *c, char *out, size_t size) {
    const union MHD_ConnectionInfo *info;
    const struct sockaddr *sa;

    out[0] = '\0';
    info = MHD_get_connection_info(c, MHD_CONNECTION_INFO_CLIENT_ADDRESS);
    if (!info || !info->client_addr)
        return;

    sa = info->client_addr;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *in4 = (const struct sockaddr_in *)sa;
        pf_inet_ntop(AF_INET, &in4->sin_addr, out, size);
    } else if (sa->sa_family == AF_INET6) {
        static const unsigned char mapped[12] = { 0, 0, 0, 0, 0,    0,
                                                  0, 0, 0, 0, 0xff, 0xff };
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
        const unsigned char *a = (const unsigned char *)&in6->sin6_addr;

        if (memcmp(a, mapped, sizeof(mapped)) == 0)
            pf_inet_ntop(AF_INET, a + 12, out, size);
        else
            pf_inet_ntop(AF_INET6, a, out, size);
    }
}

/* Request headers as two arrays of slices of libmicrohttpd's strings. */
struct headers {
    pstring_t *names, *values;
    size_t count, max;
};

static enum MHD_Result add_header(
    void *cls,
    enum MHD_ValueKind kind,
    const char *key,
    size_t keyLength,
    const char *value,
    size_t valueLength
) {
    struct headers *h = cls;
    (void)kind;

    if (h->count == h->max)
        return MHD_NO;

    pstrwrapb(&h->names[h->count], (char *)key, keyLength, keyLength);
    pstrwrapb(
        &h->values[h->count],
        (char *)(value ? value : ""),
        value ? valueLength : 0,
        value ? valueLength : 0
    );
    h->count++;
    return MHD_YES;
}

/* Starts the exchange of `r`. Returns NULL with errno set. */
static pstrhttp_ctx_t *begin(struct req *r, const char *method) {
    struct mhd *m = r->m;
    pstrhttp_t *srv = m->srv;
    struct pstrhttp__request q = { 0 };
    struct headers h = { 0 };
    pstrhttp_ctx_t *ctx = NULL;
    char address[64];
    size_t size;
    int count;

    count = MHD_get_connection_values_n(
        r->connection, MHD_HEADER_KIND, NULL, NULL
    );
    h.max = count > 0 ? (size_t)count : 0;
    size = (h.max ? h.max : 1) * sizeof(pstring_t);

    h.names = pstrhttp__alloc(srv, size);
    h.values = pstrhttp__alloc(srv, size);
    if (!h.names || !h.values) {
        errno = ENOMEM;
        goto done;
    }

    MHD_get_connection_values_n(r->connection, MHD_HEADER_KIND, add_header, &h);
    client_address(r->connection, address, sizeof(address));

    pstrwrap(&q.method, (char *)method, 0, 0);
    pstrwrapb(&q.target, req_uri(r), r->uriLength, r->uriLength);
    pstrwrap(&q.remoteAddr, address, 0, 0);
    q.headerNames = h.names;
    q.headerValues = h.values;
    q.headerCount = h.count;
    q.secure = m->tls;

    ctx = pstrhttp__exchange_begin(srv, &pstrhttp__backend_microhttpd, r, &q);

done:
    pstrhttp__free(srv, h.names, size);
    pstrhttp__free(srv, h.values, size);
    return ctx;
}

/* Runs the pipeline of `r` and turns the outcome into the handler's
   result. */
static enum MHD_Result drive(struct req *r) {
    /* A parked exchange is still counted, and is let through. */
    if (!busy_enter(r)) {
        if (r->ctx) {
            pstrhttp__exchange_aborted(r->ctx);
            pstrhttp__exchange_done(r->ctx);
            r->ctx = NULL;
        }
        r->state = REQ_FAILED;
        return MHD_NO;
    }

    r->state = REQ_RUN;
    if (pstrhttp__exchange_run(r->ctx) == PSTRHTTP__RUN_BODY) {
        r->state = REQ_READING;
        r->bodyRead = true;
    }

    if (r->state != REQ_PARKED)
        busy_leave(r);

    /* REQ_HELD, REQ_SENT, REQ_READING and REQ_PARKED go on; a failed
       `send` closes the connection. */
    return r->state == REQ_FAILED ? MHD_NO : MHD_YES;
}

/* Answers without an exchange: 503 if one couldn't start. */
static enum MHD_Result refuse(struct MHD_Connection *c) {
    static const char text[] = "Service Unavailable";
    struct MHD_Response *res;
    enum MHD_Result rc;

    res = MHD_create_response_from_buffer_static(sizeof(text) - 1, text);
    if (!res)
        return MHD_NO;

    MHD_add_response_header(res, MHD_HTTP_HEADER_CONNECTION, "close");
    rc = MHD_queue_response(c, MHD_HTTP_SERVICE_UNAVAILABLE, res);
    MHD_destroy_response(res);
    return rc;
}

static enum MHD_Result on_body(struct req *r, const char *data, size_t size) {
    switch (r->state) {
    case REQ_READING:
        if (pstrhttp__exchange_body(r->ctx, data, size))
            r->state = REQ_DISCARD;
        return MHD_YES;

    case REQ_DISCARD:
        r->discarded += size;
        return r->discarded <= DISCARD_MAX ? MHD_YES : MHD_NO;

    default:
        /* Data before RUN_BODY breaks the contract: give up. */
        return MHD_NO;
    }
}

static enum MHD_Result access_handler(
    void *cls,
    struct MHD_Connection *connection,
    const char *url,
    const char *method,
    const char *version,
    const char *uploadData,
    size_t *uploadSize,
    void **reqCls
) {
    struct req *r = *reqCls;
    (void)cls, (void)url, (void)version;

    if (!r)
        return MHD_NO; /* The URI log callback always sets it */

    if (*uploadSize) {
        enum MHD_Result rc = on_body(r, uploadData, *uploadSize);
        *uploadSize = 0;
        return rc;
    }

    switch (r->state) {
    case REQ_NEW:
        r->connection = connection;
        r->ctx = begin(r, method);
        if (!r->ctx) {
            r->state = REQ_FAILED;
            return refuse(connection);
        }
        return drive(r);

    case REQ_READING:
        /* The final call: the body is complete. A failure here is
           raised by the pipeline. */
        pstrhttp__exchange_body(r->ctx, NULL, 0);
        return drive(r);

    case REQ_PARKED: {
        struct mhd *m = r->m;
        bool cancelled;

        pf_mtx_lock(&m->lock);
        cancelled = r->cancelled;
        if (!cancelled)
            listremove(parked(m), r);
        pf_mtx_unlock(&m->lock);

        if (cancelled) {
            /* The context is the user's until `pstrhttp_resume`. */
            r->ctx = NULL;
            r->state = REQ_FAILED;
            busy_leave(r);
            return MHD_NO;
        }
        return drive(r);
    }

    case REQ_DISCARD:
        return drive(r);

    case REQ_HELD: {
        enum MHD_Result rc;

        rc = MHD_queue_response(r->connection, r->heldStatus, r->held);
        MHD_destroy_response(r->held);
        r->held = NULL;
        r->state = rc == MHD_YES ? REQ_SENT : REQ_FAILED;
        return rc;
    }

    default:
        return MHD_NO;
    }
}

static void *uri_log(void *cls, const char *uri, struct MHD_Connection *c) {
    struct mhd *m = cls;
    size_t length = strlen(uri), size = sizeof(struct req) + length + 1;
    struct req *r;
    (void)c;

    /* Without memory the access handler sees NULL and closes. */
    r = pstrhttp__alloc(m->srv, size);
    if (!r)
        return NULL;

    r->m = m;
    r->size = size;
    r->uriLength = length;
    memcpy(req_uri(r), uri, length + 1);
    return r;
}

static void completed(
    void *cls,
    struct MHD_Connection *connection,
    void **reqCls,
    enum MHD_RequestTerminationCode toe
) {
    struct mhd *m = cls;
    struct req *r = *reqCls;
    (void)connection, (void)toe;

    if (!r)
        return;

    /* Ended before the response: the client went away, a timeout, or
       the daemon stopped. A suspended connection can't end here. */
    if (r->ctx) {
        pstrhttp__exchange_aborted(r->ctx);
        pstrhttp__exchange_done(r->ctx);
        r->ctx = NULL;
    }
    /* A 101 that never went out. After `on_upgrade` this runs once the
       WebSocket thread released the connection. */
    if (r->upgrading) {
        pstrhttp__exchange_aborted(r->upgrading);
        pstrhttp__exchange_done(r->upgrading);
        r->upgrading = NULL;
        upgrade_leave(m);
    }
    busy_leave(r);
    if (r->held)
        MHD_destroy_response(r->held);

    *reqCls = NULL;
    pstrhttp__free(m->srv, r, r->size);
}

static void mhd_log(void *cls, const char *format, va_list ap) {
    struct mhd *m = cls;
    char message[512];
    size_t length;

    vsnprintf(message, sizeof(message), format, ap);
    length = strlen(message);
    while (length
           && (message[length - 1] == '\n' || message[length - 1] == '\r'))
        message[--length] = '\0';

    pstrhttp__log(m->srv, PSTRHTTP_LOG_WARN, "microhttpd: %s", message);
}

/* ------------------------------------------------------------------------ */
/* Streams                                                                  */
/* ------------------------------------------------------------------------ */

static ssize_t stream_read(void *cls, uint64_t pos, char *buf, size_t max) {
    struct sresp *sr = cls;
    size_t n;
    (void)pos;

    switch (pstrhttp__stream_pull(sr->stream, buf, max, &n)) {
    case PSTRHTTP__PULL_DATA:
        return (ssize_t)n;
    case PSTRHTTP__PULL_EOF:
        return MHD_CONTENT_READER_END_OF_STREAM;
    case PSTRHTTP__PULL_CLOSED:
        return MHD_CONTENT_READER_END_WITH_ERROR;
    default:
        break;
    }

    /* Suspended first: resuming a connection that isn't is undefined.
       Returning 0 is right either way: the reader is called again once
       the connection is resumed, by `kick` or right here. */
    MHD_suspend_connection(sr->connection);
    if (!pstrhttp__stream_sleep(sr->stream))
        MHD_resume_connection(sr->connection);
    return 0;
}

/* libmicrohttpd is done with the response: the exchange ends. */
static void stream_free(void *cls) {
    struct sresp *sr = cls;
    struct mhd *m = sr->m;
    pstrhttp_ctx_t *ctx = sr->ctx;

    pf_mtx_lock(&m->lock);
    listremove(streams(m), sr);
    if (--m->busy == 0)
        pf_cnd_broadcast(&m->idle);
    pf_mtx_unlock(&m->lock);

    /* May free `sr`, which is in the arena. */
    pstrhttp__exchange_done(ctx);
}

static struct MHD_Response *stream_response(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;
    struct mhd *m = r->m;
    struct MHD_Response *res;
    struct sresp *sr;

    sr = allocate(pstrhttp__ctx_arena(ctx), sizeof(*sr));
    if (!sr)
        return NULL;
    memset(sr, 0, sizeof(*sr));
    sr->m = m;
    sr->ctx = ctx;
    sr->stream = ctx->stream;
    sr->connection = r->connection;

    res = MHD_create_response_from_callback(
        MHD_SIZE_UNKNOWN, 16 << 10, stream_read, sr, stream_free
    );
    if (!res)
        return NULL;

    /* Shutdown can't be past waiting: this exchange is busy. */
    pf_mtx_lock(&m->lock);
    m->busy++;
    listpush(streams(m), sr);
    pf_mtx_unlock(&m->lock);
    return res;
}

/* ------------------------------------------------------------------------ */
/* Responses and suspension                                                 */
/* ------------------------------------------------------------------------ */

static struct MHD_Response *make_response(pstrhttp_ctx_t *ctx, int status) {
    struct MHD_Response *res;
    bool body = pstrhttp__response_has_body(ctx);

    /* libmicrohttpd leaves the body of HEAD responses out itself, and
       announces the length of the GET body. */
    if (ctx->method == PSTRHTTP_HEAD && status >= 200 && status != 204
        && status != 304)
        body = true;

    if (body && ctx->streaming) {
        res = stream_response(ctx);
    } else if (body && ctx->resFd >= 0) {
        /* libmicrohttpd closes the descriptor with the response. */
        res = MHD_create_response_from_fd_at_offset64(
            ctx->resLength, ctx->resFd, ctx->resOffset
        );
        if (res)
            ctx->resFd = -1;
    } else if (body) {
        res = MHD_create_response_from_buffer_copy(
            pstrlen(&ctx->resBody), pstrbuf(&ctx->resBody)
        );
    } else {
        res = MHD_create_response_empty(MHD_RF_NONE);
    }
    if (!res)
        return NULL;

    VECFOREACH(ctx->resHeaders, h) {
        /* Names and values are NUL-terminated arena copies. */
        if (MHD_add_response_header(res, pstrbuf(&h->name), pstrbuf(&h->value))
            == MHD_NO)
            pstrhttp_log(
                ctx,
                PSTRHTTP_LOG_WARN,
                "microhttpd refused response header %.*s",
                (int)pstrlen(&h->name),
                pstrbuf(&h->name)
            );
    }
    return res;
}

static int mhd_send(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;
    struct MHD_Response *res;
    int status = ctx->status, error = 0;
    bool streamed;

    /* Interim responses only exist as part of an upgrade. */
    if (status < 200) {
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "status %d can't be sent as a final response",
            status
        );
        ctx->status = status = 500;
        pstrhttp__body_reset(ctx);
    }

    res = make_response(ctx, status);
    /* A stream ends the exchange when libmicrohttpd frees it. */
    streamed = res && ctx->streaming;
    if (!res) {
        error = ENOMEM;
        r->state = REQ_FAILED;
    } else if (!r->bodyRead && ctx->input == PSTRHTTP__INPUT_NONE) {
        /* No body: hold the response for the final call, see the
           overview, so the connection stays open. */
        r->held = res;
        r->heldStatus = (unsigned)status;
        r->state = REQ_HELD;
    } else {
        /* After the body, or early when it was never read. */
        if (MHD_queue_response(r->connection, (unsigned)status, res) == MHD_NO)
            error = EIO;
        MHD_destroy_response(res);
        r->state = error ? REQ_FAILED : REQ_SENT;
    }

    /* The response holds a copy of everything: the exchange is over. */
    r->ctx = NULL;
    if (!streamed)
        pstrhttp__exchange_done(ctx);
    return error;
}

/* The WebSocket thread is done with the connection. */
static void ws_release(void *data) {
    struct req *r = data;
    struct mhd *m = r->m;

    /* `r` is freed by `completed` from here on; `m` lives while the
       upgrade is busy. */
    MHD_upgrade_action(r->urh, MHD_UPGRADE_ACTION_CLOSE);
    upgrade_leave(m);
}

/* The 101 was written: the connection is ours. */
static void on_upgrade(
    void *cls,
    struct MHD_Connection *connection,
    void *reqCls,
    const char *extra,
    size_t extraLength,
    MHD_socket sock,
    struct MHD_UpgradeResponseHandle *urh
) {
    struct req *r = cls;
    pstrhttp_ctx_t *ctx = r->upgrading;
    (void)connection, (void)reqCls;

    r->upgrading = NULL;
    r->upgraded = true;
    r->urh = urh;
    pstrhttp__ws_attach(
        ctx, (pf_socket_t)sock, extra, extraLength, ws_release, r
    );
}

static int mhd_upgrade(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;
    struct mhd *m = r->m;
    struct MHD_Response *res;

    res = MHD_create_response_for_upgrade(on_upgrade, r);
    if (!res) {
        r->state = REQ_FAILED;
        r->ctx = NULL;
        pstrhttp__exchange_done(ctx);
        return ENOMEM;
    }
    /* `Connection: Upgrade` is ours to send, among the rest. */
    VECFOREACH(ctx->resHeaders, h) {
        if (MHD_add_response_header(res, pstrbuf(&h->name), pstrbuf(&h->value))
            == MHD_NO)
            pstrhttp_log(
                ctx,
                PSTRHTTP_LOG_WARN,
                "microhttpd refused response header %.*s",
                (int)pstrlen(&h->name),
                pstrbuf(&h->name)
            );
    }

    /* Shutdown can't be past waiting: this exchange is busy. */
    pf_mtx_lock(&m->lock);
    m->busy++;
    pf_mtx_unlock(&m->lock);

    /* A handshake has no body, so the 101 waits for the final call:
       queued early, libmicrohttpd would close instead of upgrading. */
    r->upgrading = ctx;
    r->ctx = NULL;
    r->held = res;
    r->heldStatus = MHD_HTTP_SWITCHING_PROTOCOLS;
    r->state = REQ_HELD;
    return 0;
}

static int mhd_park(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;
    struct mhd *m = r->m;

    /* Called from the access handler, as libmicrohttpd requires. */
    MHD_suspend_connection(r->connection);
    r->state = REQ_PARKED;

    pf_mtx_lock(&m->lock);
    listpush(parked(m), r);
    pf_mtx_unlock(&m->lock);
    return 0;
}

static void mhd_unpark(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;

    /* Any thread; the access handler is called again in the same state.
       `busy` keeps the daemon running until then. */
    MHD_resume_connection(r->connection);
}

static void mhd_kick(pstrhttp_ctx_t *ctx) {
    struct req *r = ctx->conn;

    /* Only a sleeping stream is kicked: its connection is suspended, so
       neither it nor `r` can go away before this. */
    MHD_resume_connection(r->connection);
}

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

static void add_option(
    struct mhd *m, size_t *n, enum MHD_OPTION option, intptr_t value, void *ptr
) {
    m->options[*n].option = option;
    m->options[*n].value = value;
    m->options[*n].ptr_value = ptr;
    ++*n;
}

/* Rounds milliseconds up to whole seconds. */
static unsigned seconds(unsigned ms) { return ms / 1000 + (ms % 1000 != 0); }

static int read_tls(struct mhd *m, const struct pstrhttp_tls *tls) {
    pstrhttp_t *srv = m->srv;
    int rc;

    if (!tls->keyFile) {
        pstrhttp__log(
            srv, PSTRHTTP_LOG_ERROR, "tls.certFile needs tls.keyFile"
        );
        return EINVAL;
    }
    if (MHD_is_feature_supported(MHD_FEATURE_TLS) != MHD_YES) {
        pstrhttp__log(
            srv, PSTRHTTP_LOG_ERROR, "libmicrohttpd was built without TLS"
        );
        return ENOTSUP;
    }

    rc = pf_read_file(tls->certFile, &m->cert, &m->certSize, srv->allocator);
    if (!rc) {
        rc = pf_read_file(tls->keyFile, &m->key, &m->keySize, srv->allocator);
        if (rc)
            pstrhttp__log(
                srv, PSTRHTTP_LOG_ERROR, "%s: %s", tls->keyFile, pf_strerror(rc)
            );
    } else {
        pstrhttp__log(
            srv, PSTRHTTP_LOG_ERROR, "%s: %s", tls->certFile, pf_strerror(rc)
        );
    }

    m->tls = rc == 0;
    return pf_errno(rc);
}

/* Fills `m->flags` and `m->options` from the server and backend
   options. */
static int configure(struct mhd *m) {
    pstrhttp_t *srv = m->srv;
    const struct pstrhttp_opt *opt = &srv->opt;
    const struct pstrhttp_microhttpd_opt *bopt = opt->backendOptions;
    const struct pstrhttp_limits *lim = &opt->limits;
    unsigned timeout = 0;
    size_t n = 0, memory;

    m->flags = MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_AUTO
        | MHD_ALLOW_SUSPEND_RESUME | MHD_USE_ERROR_LOG;
    if (srv->hasWs) {
        if (MHD_is_feature_supported(MHD_FEATURE_UPGRADE) != MHD_YES) {
            pstrhttp__log(
                srv,
                PSTRHTTP_LOG_ERROR,
                "libmicrohttpd was built without upgrade support"
            );
            return ENOTSUP;
        }
        m->flags |= MHD_ALLOW_UPGRADE;
    }

    if (bopt) {
        /* One connection per thread can't suspend, and the daemon
           always gets the listening socket from here. */
        if (bopt->flags
            & (MHD_USE_THREAD_PER_CONNECTION | MHD_USE_NO_LISTEN_SOCKET)) {
            pstrhttp__log(
                srv,
                PSTRHTTP_LOG_ERROR,
                "microhttpd: flags 0x%x conflict with the server options",
                bopt->flags
            );
            return EINVAL;
        }
        m->flags |= bopt->flags;
    }

    if (opt->tls.certFile) {
        int rc = read_tls(m, &opt->tls);
        if (rc)
            return rc;

        m->flags |= MHD_USE_TLS;
        add_option(m, &n, MHD_OPTION_HTTPS_MEM_CERT, 0, m->cert);
        add_option(m, &n, MHD_OPTION_HTTPS_MEM_KEY, 0, m->key);
        if (opt->tls.keyPassword)
            add_option(
                m,
                &n,
                MHD_OPTION_HTTPS_KEY_PASSWORD,
                0,
                (void *)opt->tls.keyPassword
            );
    }

    add_option(m, &n, MHD_OPTION_LISTEN_SOCKET, (intptr_t)m->listen, NULL);

    if (opt->ioThreads > 1)
        add_option(
            m, &n, MHD_OPTION_THREAD_POOL_SIZE, (intptr_t)opt->ioThreads, NULL
        );

    /* One inactivity timeout stands for the three: the longest wins, so
       no stage is cut short. */
    if (lim->headerTimeoutMs > timeout)
        timeout = lim->headerTimeoutMs;
    if (lim->bodyTimeoutMs > timeout)
        timeout = lim->bodyTimeoutMs;
    if (lim->idleTimeoutMs > timeout)
        timeout = lim->idleTimeoutMs;
    timeout = timeout ? seconds(timeout) : DEFAULT_TIMEOUT;
    add_option(m, &n, MHD_OPTION_CONNECTION_TIMEOUT, (intptr_t)timeout, NULL);

    /* The request line and headers live in the connection memory. */
    memory = (lim->maxHeaders ? lim->maxHeaders : DEFAULT_MAX_HEADERS)
        + MEMORY_EXTRA;
    if (memory < MEMORY_MIN)
        memory = MEMORY_MIN;
    add_option(
        m, &n, MHD_OPTION_CONNECTION_MEMORY_LIMIT, (intptr_t)memory, NULL
    );

    if (lim->maxConnections)
        add_option(
            m,
            &n,
            MHD_OPTION_CONNECTION_LIMIT,
            (intptr_t)lim->maxConnections,
            NULL
        );
    if (lim->maxPerAddress)
        add_option(
            m,
            &n,
            MHD_OPTION_PER_IP_CONNECTION_LIMIT,
            (intptr_t)lim->maxPerAddress,
            NULL
        );

    /* The user's options come last, so they win. */
    if (bopt && bopt->options)
        add_option(m, &n, MHD_OPTION_ARRAY, 0, (void *)bopt->options);

    add_option(m, &n, MHD_OPTION_END, 0, NULL);
    return 0;
}

/* Binds the listening socket, or takes the user's. */
static int bind_socket(struct mhd *m) {
    const struct pstrhttp_opt *opt = &m->srv->opt;
    pf_sockaddr_t addr;
    char service[16];
    const char *host;
    int rc, port;

    if (opt->flags & PSTRHTTP_OPT_SOCKET) {
        m->listen = (pf_socket_t)opt->socket;
        m->ownsListen = false;
    } else {
        if (opt->port < 0 || opt->port > 65535)
            return EINVAL;

        /* No address: IPv4 only, or both with PSTRHTTP_OPT_IPV6. */
        host = opt->address;
        if (!host && !(opt->flags & PSTRHTTP_OPT_IPV6))
            host = "0.0.0.0";

        snprintf(service, sizeof(service), "%d", opt->port);
        rc = pf_tcp_listen(&m->listen, host, service, 0);
        if (rc) {
            pstrhttp__log(
                m->srv,
                PSTRHTTP_LOG_ERROR,
                "can't listen on %s port %d: %s",
                host ? host : "[::]",
                opt->port,
                pf_strerror(rc)
            );
            return pf_errno(rc);
        }
        m->ownsListen = true;
    }

    rc = pf_getsockname(m->listen, &addr);
    port = rc ? rc : pf_sockaddr_port(&addr);
    if (port < 0)
        return pf_errno(port);

    m->port = port;
    return 0;
}

static void mhd_destroy(pstrhttp_t *srv) {
    struct mhd *m = srv->backendData;

    if (!m)
        return;

    if (m->ownsListen)
        pf_socket_close(m->listen);
    pf_socket_close(m->wake[0]);
    pf_socket_close(m->wake[1]);
    if (m->cert)
        pf_read_file_free(m->cert, m->certSize, srv->allocator);
    if (m->key) {
        memset(m->key, 0, m->keySize);
        pf_read_file_free(m->key, m->keySize, srv->allocator);
    }
    pf_cnd_destroy(&m->idle);
    pf_mtx_destroy(&m->lock);
    pstrhttp__free(srv, m, sizeof(*m));
    srv->backendData = NULL;
}

static int mhd_create(pstrhttp_t *srv) {
    struct mhd *m;
    int rc;

    m = pstrhttp__alloc(srv, sizeof(*m));
    if (!m)
        return ENOMEM;

    m->srv = srv;
    m->listen = m->wake[0] = m->wake[1] = PF_SOCKET_INVALID;
    listinit(struct req, link, &m->parked);
    listinit(struct sresp, link, &m->streams);
    if (pf_mtx_init(&m->lock, pf_mtx_plain) != pf_thrd_success) {
        pstrhttp__free(srv, m, sizeof(*m));
        return ENOMEM;
    }
    if (pf_cnd_init(&m->idle) != pf_thrd_success) {
        pf_mtx_destroy(&m->lock);
        pstrhttp__free(srv, m, sizeof(*m));
        return ENOMEM;
    }
    srv->backendData = m;

    rc = pf_socketpair(m->wake, AF_UNIX, SOCK_STREAM, PF_SOCK_NONBLOCK);
    if (rc) {
        rc = pf_errno(rc);
        goto fail;
    }

    rc = bind_socket(m);
    if (!rc)
        rc = configure(m);
    if (!rc)
        return 0;

fail:
    mhd_destroy(srv);
    return rc;
}

static int start_daemon(struct mhd *m) {
    m->daemon = MHD_start_daemon(
        m->flags,
        0,
        NULL,
        NULL,
        access_handler,
        m,
        MHD_OPTION_EXTERNAL_LOGGER, /* First, or early messages go to stderr */
        mhd_log,
        m,
        MHD_OPTION_URI_LOG_CALLBACK,
        uri_log,
        m,
        MHD_OPTION_NOTIFY_COMPLETED,
        completed,
        m,
        MHD_OPTION_ARRAY,
        m->options,
        MHD_OPTION_END
    );

    if (!m->daemon) {
        pstrhttp__log(
            m->srv, PSTRHTTP_LOG_ERROR, "microhttpd: can't start the daemon"
        );
        return EIO;
    }
    return 0;
}

/* Blocks until `stop` wrote to the socket pair. */
static void wait_stop(struct mhd *m) {
    pf_pollfd_t p = { 0 };
    char byte;

    p.fd = m->wake[0];
    p.events = POLLIN;
    for (;;) {
        if (pf_poll(&p, 1, NULL) > 0 && pf_recv(m->wake[0], &byte, 1, 0) > 0)
            return;
    }
}

/* Cancels the parked exchanges that can be, and closes the streams,
   with `m->lock` held. Connections are resumed without the lock:
   libmicrohttpd's own lock may be held while it calls `completed`, which
   takes ours. */
static void cancel_parked(struct mhd *m) {
    list_t storage = LIST_INIT, wakeStorage = LIST_INIT;
    req_list cancelled = listinit(struct req, link, &storage);
    wake_list asleep = listinit(struct sresp, wake, &wakeStorage);
    struct req *r;
    struct sresp *sr;

    LISTFOREACH_SAFE(parked(m), it) {
        if (pstrhttp__exchange_cancel(it->ctx)) {
            listremove(parked(m), it);
            it->cancelled = true;
            listpush(cancelled, it);
        }
    }
    /* A sleeping stream stays suspended until we resume it, so `sr`
       can't be freed before. */
    LISTFOREACH(streams(m), it) {
        if (pstrhttp__stream_close(it->stream))
            listpush(asleep, it);
    }
    if (listisempty(cancelled) && listisempty(asleep))
        return;

    pf_mtx_unlock(&m->lock);
    /* Unlinked before the resume: then the access handler owns `r`. */
    while ((r = listshift(cancelled)))
        MHD_resume_connection(r->connection);
    while ((sr = listshift(asleep)))
        MHD_resume_connection(sr->connection);
    pf_mtx_lock(&m->lock);
}

static int64_t now_ms(void) {
    struct timespec ts;

    pf_clock_gettime(PF_CLOCK_MONOTONIC, &ts);
    return pf_timespec_to_ns(ts) / 1000000;
}

static void shutdown_daemon(struct mhd *m) {
    int64_t start = now_ms();

    /* Stop accepting; the listening socket stays ours. WebSocket
       clients are asked to leave. */
    MHD_quiesce_daemon(m->daemon);
    pstrhttp__ws_going_away(m->srv);

    /* Let parked exchanges and running steps finish, and keep the others
       from starting again: they get their connection closed. Past the
       timeout, parked exchanges are cancelled; until they all are, the
       next tick tries again. */
    pf_mtx_lock(&m->lock);
    m->closing = true;
    while (m->busy) {
        unsigned timeout = pstrhttp__stop_timeout(m->srv);
        int64_t left = timeout == PSTRHTTP__NO_STOP
            ? SHUTDOWN_TICK
            : start + (int64_t)timeout - now_ms();
        struct timespec deadline;

        if (left <= 0) {
            /* Only sets a flag: the releases take our lock later. */
            pstrhttp__ws_abort(m->srv);
            cancel_parked(m);
            if (!m->busy)
                break;
            left = SHUTDOWN_TICK;
        }
        if (left > SHUTDOWN_TICK)
            left = SHUTDOWN_TICK;

        pf_deadline_ns(&deadline, left * 1000000);
        pf_cnd_timedwait(&m->idle, &m->lock, &deadline);
    }
    pf_mtx_unlock(&m->lock);

    MHD_stop_daemon(m->daemon);
    m->daemon = NULL;
}

static int mhd_run(pstrhttp_t *srv) {
    struct mhd *m = srv->backendData;
    int rc = start_daemon(m);

    if (rc)
        return rc;

    /* The daemon's threads serve; this one waits for `stop`. */
    wait_stop(m);
    shutdown_daemon(m);
    return 0;
}

static int serve_thread(void *arg) {
    struct mhd *m = arg;

    wait_stop(m);
    shutdown_daemon(m);
    return 0;
}

static int mhd_start(pstrhttp_t *srv) {
    struct mhd *m = srv->backendData;
    int rc = start_daemon(m);

    if (rc)
        return rc;

    if (pf_thrd_create(&m->thread, serve_thread, m) != pf_thrd_success) {
        MHD_stop_daemon(m->daemon);
        m->daemon = NULL;
        return EAGAIN;
    }
    m->hasThread = true;
    return 0;
}

static void mhd_stop(pstrhttp_t *srv) {
    struct mhd *m = srv->backendData;
    char byte = 1;

    /* Async-signal-safe: one send on a non-blocking socket. If the
       buffer is full a stop is already pending. */
    pf_send(m->wake[1], &byte, 1, 0);
}

static void mhd_join(pstrhttp_t *srv) {
    struct mhd *m = srv->backendData;

    if (m->hasThread) {
        pf_thrd_join(m->thread, NULL);
        m->hasThread = false;
    }
}

static int mhd_port(const pstrhttp_t *srv) {
    const struct mhd *m = srv->backendData;
    return m ? m->port : 0;
}

const struct pstrhttp__backend pstrhttp__backend_microhttpd = {
    .name = "microhttpd",
    .id = PSTRHTTP_BACKEND_MICROHTTPD,
    .caps = PSTRHTTP__CAP_TLS | PSTRHTTP__CAP_SUSPEND | PSTRHTTP__CAP_SOCKET
        | PSTRHTTP__CAP_FD | PSTRHTTP__CAP_STREAM | PSTRHTTP__CAP_WS,
    .create = mhd_create,
    .destroy = mhd_destroy,
    .run = mhd_run,
    .start = mhd_start,
    .stop = mhd_stop,
    .join = mhd_join,
    .port = mhd_port,
    .send = mhd_send,
    .park = mhd_park,
    .unpark = mhd_unpark,
    .kick = mhd_kick,
    .upgrade = mhd_upgrade,
};

/* ------------------------------------------------------------------------ */
/* Native handles                                                           */
/* ------------------------------------------------------------------------ */

PSTR_API struct MHD_Daemon *pstrhttp_microhttpd_daemon(pstrhttp_t *srv) {
    struct mhd *m;

    if (!srv || srv->backend != &pstrhttp__backend_microhttpd)
        return NULL;

    m = srv->backendData;
    return m ? m->daemon : NULL;
}

PSTR_API struct MHD_Connection *pstrhttp_microhttpd_connection(
    pstrhttp_ctx_t *ctx
) {
    struct req *r;

    if (!ctx || ctx->backend != &pstrhttp__backend_microhttpd)
        return NULL;

    r = ctx->conn;
    return r->connection;
}
