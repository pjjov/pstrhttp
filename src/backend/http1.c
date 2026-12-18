/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in HTTP/1.1 backend.

    Threads: `ioThreads` event loops (one by default), each with its own
    poller, connections and timers. A connection stays on one loop, which
    is the only thread touching it. Loop 0 also accepts, and deals new
    connections out in turn. `pstrhttp_run` is loop 0 on the calling
    thread; `pstrhttp_start` gives it a thread of its own.

    Other threads reach a loop only through its mailbox, an `mpsc` of
    connections (no allocation, so it can't fail): a new connection, an
    `unpark`, a `kick`, or a WebSocket being released. `conn.state` says
    which. A connection is never in the mailbox twice: each of these
    happens once, to a connection that waits for exactly that.

    A connection is a state machine. `advance` runs steps until one must
    wait, and `arm` then asks the poller for what the state waits for and
    sets the matching timer:

        HEAD      reading a request head, or idle between requests
        BODY      feeding the body to the exchange
        CONTINUE  writing `100 Continue`, then BODY
        PARKED    waiting for `unpark`
        WRITE     writing the response, then DRAIN, HEAD or LINGER
        SLEEP     in the middle of a streamed response: waiting for `kick`
        DRAIN     dropping what is left of a body nobody read
        UPGRADE   writing the 101, then WS
        WS        the WebSocket thread has the socket, until it releases it
        LINGER    no more output: dropping input for a moment, as closing
                  with unread input could destroy the response on its way

    `exchange_run` only happens in `run`; the calls it makes back (`send`,
    `park`, `upgrade`) just prepare the next state. The exchange lives
    until its response is written, so bodies aren't copied. Requests that
    can't be parsed never become exchanges: they get a plain error and the
    connection is closed, as nobody knows where the next one starts.

    Pipelined requests wait in the input buffer until the response before
    them is written. While parked or asleep the connection still reads
    (into that buffer, up to a limit) to notice a client that leaves: a
    suspended exchange is then cancelled and a stream closed at once. A
    client that only shuts down its sending side looks the same, and is
    treated the same.

    Timers: every kind has one fixed duration, so a list per kind is
    sorted by itself, with O(1) updates.

    Shutdown: loop 0 stops accepting and tells the others. Each loop
    closes connections that aren't in an exchange, then lets the rest
    finish; past the stop timeout it cancels or closes them. A loop ends
    once it has no connections and no more can arrive.
*/

#include "backend.h"

#include "h1.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/io.h>
#include <cpolyfill/poller.h>
#include <cpolyfill/random.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/list.h>
#include <iter/mpsc.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** Defaults for `limits`. */
#define DEFAULT_MAX_HEADERS ((size_t)16 << 10)
#define DEFAULT_HEADER_MS 30000
#define DEFAULT_BODY_MS 60000
#define DEFAULT_IDLE_MS 60000

/** Time without any progress writing a response, and time to drop input
    before closing. */
#define WRITE_MS 60000
#define LINGER_MS 2000

/** Buffers start at BUFFER_MIN, and idle connections keep no more. */
#define BUFFER_MIN ((size_t)4 << 10)
#define BODY_CHUNK ((size_t)64 << 10)

/** Input buffered while the exchange is parked. */
#define PARKED_MAX ((size_t)16 << 10)

/** Bodies up to this size are copied behind the head, to go out in one
    packet; files and streams are read in pieces of it. */
#define OUT_CHUNK ((size_t)16 << 10)

/** Bytes written before other connections get a turn. */
#define WRITE_BUDGET ((size_t)1 << 20)

/** Unread body bytes dropped to keep a connection open. */
#define DISCARD_MAX ((size_t)64 << 10)

/** Longest wait of shutdown between two looks at the stop timeout: a
    later `pstrhttp_stop` may have shortened it. */
#define SHUTDOWN_TICK_NS (20 * (uint64_t)1000000)

/** Pause in accepting when the system is out of descriptors or memory. */
#define ACCEPT_PAUSE_NS (100 * (uint64_t)1000000)

#define EVENTS_MAX 64
#define ACCEPTS_PER_EVENT 64

enum state {
    ST_NEW, /** In the mailbox of its loop for the first time */
    ST_HEAD,
    ST_RUN, /** Inside `run` */
    ST_BODY,
    ST_CONTINUE,
    ST_PARKED,
    ST_WRITE,
    ST_SLEEP,
    ST_DRAIN,
    ST_UPGRADE,
    ST_WS,
    ST_LINGER,
    ST_FAILED, /** `send` failed: close */
    ST_CLOSED, /** In the graveyard */
};

enum timer {
    T_HEAD,
    T_BODY,
    T_IDLE,
    T_WRITE,
    T_LINGER,
    T_COUNT,
    T_NONE = T_COUNT,
};

struct buffer {
    char *data;
    size_t pos, length, capacity; /** Bytes `pos` to `length` are left */
};

struct conn {
    struct loop *loop;
    enum state state;
    pf_socket_t sock;
    int pollId;       /** 0 if not registered */
    unsigned events;  /** Registered for */
    list_node_t link; /** In `loop->conns` or `loop->graveyard` */
    mpsc_node_t mail;

    list_node_t timerLink;
    enum timer timer;
    uint64_t deadline;
    bool progress; /** Bytes were written since the timer was set */

    char address[48]; /** Zero-padded: the key of `http1.addresses` */

    /* Input. */
    struct buffer in;
    struct pstrhttp__h1_scan scan;
    bool fresh; /** No request arrived yet */
    bool eof;   /** The client won't send more */

    /* Current request. */
    pstrhttp_ctx_t *ctx; /** Until the response is written */
    int minor;
    bool keepAlive;
    bool expect;   /** The client waits for `100 Continue` */
    bool chunked;  /** Request body framing */
    bool bodyDone; /** The body was read to its end */
    uint64_t bodyLeft;
    struct pstrhttp__h1_chunked decoder;
    size_t discarded;

    /* Response: `out`, then whichever source is set. */
    struct buffer out;
    const char *data; /** In the exchange */
    size_t dataLeft;
    int fd; /** Of the exchange, -1 if none */
    uint64_t fdOffset, fdLeft;
    pstrhttp_stream_t *stream;
    bool resChunked;
    size_t budget;
};

typedef list(struct conn, link) conn_list;
typedef list(struct conn, timerLink) timer_list;
typedef mpsc(struct conn, mail) mailbox;

/** Key of `http1.addresses`. */
struct address {
    char text[48];
};

struct loop {
    struct http1 *h;
    pf_poller_t poller;
    bool hasPoller;
    pf_thrd_t thread;
    bool hasThread;

    mpsc_t mail;
    /** Threads inside `post`: the loop can't be freed before they leave. */
    PF_ATOMIC(int) senders;

    list_t conns;
    list_t graveyard; /** Closed, freed after the batch of events */
    list_t timers[T_COUNT];

    bool closing;
    uint64_t closingSince;

    time_t dateTime;
    char date[64];
    struct pstrhttp__h1_request request; /** Scratch, large */
};

struct http1 {
    pstrhttp_t *srv;
    struct loop *loops;
    size_t loopCount;

    size_t maxHeaders;
    uint64_t durations[T_COUNT]; /** ns */

    PF_ATOMIC(int) stop;         /** `pstrhttp_stop` was called */
    PF_ATOMIC(int) acceptorDone; /** No more new connections */

    /* Listening, loop 0. */
    pf_socket_t listen;
    bool ownsListen;
    int port;
    int listenId;
    bool accepting;
    uint64_t pauseUntil;
    size_t next; /** Loop of the next connection */

    /* Connection limits. */
    PF_ATOMIC(size_t) count;
    PF_ATOMIC(int) full; /** Loop 0 waits for `count` to drop */
    pf_mtx_t addressLock;
    dict(struct address, size_t) addresses; /** NULL without a limit */
    uint64_t hashKey[2];
};

static conn_list conns(struct loop *l) { return (conn_list)&l->conns; }
static conn_list graveyard(struct loop *l) { return (conn_list)&l->graveyard; }
static timer_list timers(struct loop *l, enum timer t) {
    return (timer_list)&l->timers[t];
}
static mailbox mail(struct loop *l) { return (mailbox)&l->mail; }

static pstrhttp_t *server(const struct conn *c) { return c->loop->h->srv; }

static int pf_errno(int code) { return code ? pf_error_to_errno(code) : 0; }

/* ------------------------------------------------------------------------ */
/* Buffers                                                                  */
/* ------------------------------------------------------------------------ */

static size_t left(const struct buffer *b) { return b->length - b->pos; }

static void buffer_free(pstrhttp_t *srv, struct buffer *b) {
    pstrhttp__free(srv, b->data, b->capacity);
    memset(b, 0, sizeof(*b));
}

/* Makes room for `room` more bytes. */
static bool reserve(pstrhttp_t *srv, struct buffer *b, size_t room) {
    size_t used = left(b), capacity = b->capacity;
    char *data;

    if (b->capacity - b->length >= room)
        return true;
    if (b->pos) {
        memmove(b->data, b->data + b->pos, used);
        b->pos = 0;
        b->length = used;
        if (b->capacity - used >= room)
            return true;
    }
    if (room > SIZE_MAX / 2 - used)
        return false;

    if (capacity < BUFFER_MIN)
        capacity = BUFFER_MIN;
    while (capacity < used + room)
        capacity *= 2;
    data = pstrhttp__alloc(srv, capacity);
    if (!data)
        return false;
    if (used)
        memcpy(data, b->data, used);
    pstrhttp__free(srv, b->data, b->capacity);
    b->data = data;
    b->length = used;
    b->capacity = capacity;
    return true;
}

static bool append(struct conn *c, const char *data, size_t length) {
    if (!reserve(server(c), &c->out, length))
        return false;
    if (length)
        memcpy(c->out.data + c->out.length, data, length);
    c->out.length += length;
    return true;
}

static bool append_string(struct conn *c, const char *s) {
    return append(c, s, strlen(s));
}

PF_PRINTF(2, 3)
static bool appendf(struct conn *c, const char *format, ...) {
    char text[128];
    va_list ap;
    int n;

    va_start(ap, format);
    n = vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < sizeof(text) && append(c, text, (size_t)n);
}

/* ------------------------------------------------------------------------ */
/* Mailbox and timers                                                       */
/* ------------------------------------------------------------------------ */

/* Hands `c` to its loop, from any thread. */
static void post(struct conn *c) {
    struct loop *l = c->loop; /* `c` isn't ours after the send */

    PF_ATOMIC_FETCH_ADD(&l->senders, 1);
    mpscsend(mail(l), c);
    pf_poller_wake(&l->poller);
    PF_ATOMIC_FETCH_SUB(&l->senders, 1);
}

static void timer_off(struct conn *c) {
    if (c->timer != T_NONE) {
        listremove(timers(c->loop, c->timer), c);
        c->timer = T_NONE;
    }
}

static void timer_restart(struct conn *c, enum timer t) {
    timer_off(c);
    c->timer = t;
    c->deadline = pf_time_ns() + c->loop->h->durations[t];
    listpush(timers(c->loop, t), c);
}

/* ------------------------------------------------------------------------ */
/* Closing                                                                  */
/* ------------------------------------------------------------------------ */

static iter_hash_t address_hash(const void *key, void *user) {
    return (iter_hash_t)pstrhttp__siphash(user, key, sizeof(struct address));
}

static int address_eq(const void *a, const void *b, void *user) {
    (void)user;
    return memcmp(a, b, sizeof(struct address)) == 0;
}

/* Counts a connection of `address`; false if there are too many. */
static bool address_enter(struct http1 *h, const char *text) {
    struct address key;
    size_t *n;
    bool ok;

    if (!h->addresses || !text[0])
        return true; /* No limit, or not an IP connection */
    memcpy(key.text, text, sizeof(key.text));

    pf_mtx_lock(&h->addressLock);
    n = dictptr(h->addresses, &key);
    if (!n)
        n = dictentry(h->addresses, &key, NULL);
    ok = n && *n < h->srv->opt.limits.maxPerAddress;
    if (ok)
        ++*n;
    pf_mtx_unlock(&h->addressLock);
    return ok;
}

static void address_leave(struct http1 *h, const char *text) {
    struct address key;
    size_t *n;

    if (!h->addresses || !text[0])
        return;
    memcpy(key.text, text, sizeof(key.text));

    pf_mtx_lock(&h->addressLock);
    n = dictptr(h->addresses, &key);
    if (n && --*n == 0)
        dictremove(h->addresses, &key, NULL, NULL);
    pf_mtx_unlock(&h->addressLock);
}

static void unregister(struct conn *c) {
    if (c->pollId > 0)
        pf_poller_remove(&c->loop->poller, c->pollId);
    c->pollId = 0;
    c->events = 0;
}

/* Ends an exchange that got no response, or not all of it. */
static void abort_exchange(struct conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;

    if (ctx) {
        c->ctx = NULL;
        pstrhttp__exchange_aborted(ctx);
        pstrhttp__exchange_done(ctx);
    }
}

/* Closes the connection. It must not be parked or asleep (see `detach`),
   as then someone else may be about to post it. */
static void close_conn(struct conn *c) {
    struct loop *l = c->loop;
    struct http1 *h = l->h;

    if (c->state == ST_CLOSED)
        return;
    c->state = ST_CLOSED;
    abort_exchange(c);
    timer_off(c);
    unregister(c);
    pf_socket_close(c->sock);
    buffer_free(h->srv, &c->in);
    buffer_free(h->srv, &c->out);
    listremove(conns(l), c);
    listpush(graveyard(l), c);

    address_leave(h, c->address);
    PF_ATOMIC_FETCH_SUB(&h->count, 1);
    if (PF_ATOMIC_LOAD(&h->full))
        pf_poller_wake(&h->loops[0].poller);
}

/* Closes a parked or sleeping connection, if nobody is waking it up yet.
   Otherwise it stays, aborted, until its mail arrives. */
static bool detach(struct conn *c) {
    if (c->state == ST_PARKED) {
        if (!pstrhttp__exchange_cancel(c->ctx))
            return false;
        c->ctx = NULL; /* The user's until `pstrhttp_resume` */
    } else if (!pstrhttp__stream_close(c->stream)) {
        return false;
    }
    close_conn(c);
    return true;
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

static const char *http_date(struct loop *l) {
    time_t now = time(NULL);

    if (now != l->dateTime) {
        l->dateTime = now;
        pstrhttp__http_date(now, l->date);
    }
    return l->date;
}

static bool status_line(struct conn *c, int status) {
    return appendf(c, "HTTP/1.1 %d %s\r\n", status, pstrhttp__reason(status));
}

/* Appends one header field. */
static bool field(struct conn *c, const pstrhttp__header *h) {
    return append(c, pstrbuf(&h->name), pstrlen(&h->name)) && append(c, ": ", 2)
        && append(c, pstrbuf(&h->value), pstrlen(&h->value))
        && append(c, "\r\n", 2);
}

/* Answers a request that has no exchange (anymore), and closes. */
static void refuse(struct conn *c, int status) {
    const char *reason = pstrhttp__reason(status);

    c->out.pos = c->out.length = 0;
    c->keepAlive = false;
    c->bodyDone = false;
    c->state = ST_WRITE;
    if (!status_line(c, status)
        || !appendf(
            c,
            "Date: %s\r\nContent-Type: text/plain; charset=utf-8\r\n",
            http_date(c->loop)
        )
        || !appendf(
            c,
            "Content-Length: %zu\r\nConnection: close\r\n\r\n",
            strlen(reason)
        )
        || !append_string(c, reason))
        close_conn(c);
}

/* Whether the connection can serve another request after this response. */
static bool reusable(const struct conn *c) {
    if (!c->keepAlive || c->eof || c->loop->closing)
        return false;
    if (c->bodyDone)
        return true;
    /* A client still waiting for `100 Continue` may or may not send the
       body now. Otherwise drop what is left, if it isn't much; the size
       of a chunked body shows later. */
    return !c->expect && (c->chunked || c->bodyLeft <= DISCARD_MAX);
}

/* Reads the next piece of the file behind what is queued. */
static bool fill_file(struct conn *c) {
    size_t n = c->fdLeft < OUT_CHUNK ? (size_t)c->fdLeft : OUT_CHUNK;
    pf_ssize_t got;

    if (!reserve(server(c), &c->out, n))
        return false;
    got = pf_pread(
        c->fd, c->out.data + c->out.length, n, (pf_off_t)c->fdOffset
    );
    if (got <= 0)
        return false; /* An error, or the file got shorter */
    c->out.length += (size_t)got;
    c->fdOffset += (uint64_t)got;
    c->fdLeft -= (uint64_t)got;
    return true;
}

static bool is_header(const pstrhttp__header *h, const char *name) {
    return pstrhttp__casecmp(&h->name, name, strlen(name));
}

static bool response_head(struct conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;
    int status = ctx->status;
    bool body = pstrhttp__response_has_body(ctx);
    bool date = false, closes = false;

    /* 1.0 clients don't know chunks: such a stream ends with the
       connection. */
    c->resChunked = ctx->streaming && c->minor;
    if (ctx->streaming && body && !c->minor)
        c->keepAlive = false;

    VECFOREACH(ctx->resHeaders, h) {
        if (is_header(h, "Connection"))
            closes |= pstrhttp__casecmp(&h->value, "close", 5);
        else if (is_header(h, "Date"))
            date = true;
    }
    c->keepAlive = !closes && reusable(c);

    if (!status_line(c, status))
        return false;
    if (!date && !appendf(c, "Date: %s\r\n", http_date(c->loop)))
        return false;
    VECFOREACH(ctx->resHeaders, h) {
        if (!field(c, h))
            return false;
    }

    if (!c->keepAlive) {
        if (!closes && !append_string(c, "Connection: close\r\n"))
            return false;
    } else if (!c->minor && !append_string(c, "Connection: keep-alive\r\n")) {
        return false;
    }

    /* HEAD responses announce the body of GET. */
    if (status != 204 && status != 304) {
        uint64_t length = ctx->resFd >= 0 ? ctx->resLength
                                          : pstrlen(&ctx->resBody);

        if (!ctx->streaming) {
            if (!appendf(
                    c, "Content-Length: %llu\r\n", (unsigned long long)length
                ))
                return false;
        } else if (
            c->resChunked && !append_string(c, "Transfer-Encoding: chunked\r\n")
        ) {
            return false;
        }
    }
    return append(c, "\r\n", 2);
}

static int http1_send(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    size_t length;

    /* Interim responses only exist as part of an upgrade. */
    if (ctx->status < 200) {
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "status %d can't be sent as a final response",
            ctx->status
        );
        ctx->status = 500;
        pstrhttp__body_reset(ctx);
    }

    if (!response_head(c))
        goto fail;

    c->state = ST_WRITE;
    if (!pstrhttp__response_has_body(ctx))
        return 0;

    if (ctx->streaming) {
        c->stream = ctx->stream;
        return 0;
    }
    if (ctx->resFd >= 0) {
        c->fd = ctx->resFd;
        c->fdOffset = ctx->resOffset;
        c->fdLeft = ctx->resLength;
        if (c->fdLeft && !fill_file(c))
            goto fail;
        return 0;
    }

    length = pstrlen(&ctx->resBody);
    if (length <= OUT_CHUNK) {
        if (!append(c, pstrbuf(&ctx->resBody), length))
            goto fail;
    } else {
        c->data = pstrbuf(&ctx->resBody);
        c->dataLeft = length;
    }
    return 0;

fail:
    c->ctx = NULL;
    c->fd = -1;
    c->state = ST_FAILED;
    pstrhttp__exchange_done(ctx);
    return ENOMEM;
}

static int http1_upgrade(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;
    bool ok = status_line(c, 101);

    VECFOREACH(ctx->resHeaders, h) { ok = ok && field(c, h); }
    if (ok && append(c, "\r\n", 2)) {
        c->state = ST_UPGRADE;
        return 0;
    }

    c->ctx = NULL;
    c->state = ST_FAILED;
    pstrhttp__exchange_done(ctx);
    return ENOMEM;
}

static int http1_park(pstrhttp_ctx_t *ctx) {
    struct conn *c = ctx->conn;

    c->state = ST_PARKED;
    return 0;
}

/* Unparked by whoever resumed the exchange, or kicked by a writer. */
static void http1_post(pstrhttp_ctx_t *ctx) { post(ctx->conn); }

/* ------------------------------------------------------------------------ */
/* Steps: each returns true if the next one can run, false to wait          */
/* ------------------------------------------------------------------------ */

/* Runs the exchange, which sets the next state through `send`, `park` or
   `upgrade`, or needs the body. */
static bool run(struct conn *c) {
    c->state = ST_RUN;
    if (pstrhttp__exchange_run(c->ctx) == PSTRHTTP__RUN_BODY) {
        c->state = ST_BODY;
        if (c->expect && !left(&c->in)) {
            c->state = ST_CONTINUE;
            if (!append_string(c, "HTTP/1.1 100 Continue\r\n\r\n"))
                close_conn(c);
        }
        c->expect = false;
    } else if (c->state == ST_RUN || c->state == ST_FAILED) {
        close_conn(c);
    }
    return true;
}

/* Starts the exchange of the parsed request. Returns NULL if it can't. */
static pstrhttp_ctx_t *begin(
    struct conn *c, const struct pstrhttp__h1_request *req
) {
    struct pstrhttp__request q = { 0 };

    q.method = req->method;
    q.target = req->target;
    q.headerNames = req->names;
    q.headerValues = req->values;
    q.headerCount = req->count;
    pstrwrap(&q.remoteAddr, c->address, 0, 0);
    return pstrhttp__exchange_begin(server(c), &pstrhttp__backend_http1, c, &q);
}

static bool step_head(struct conn *c) {
    struct pstrhttp__h1_request *req = &c->loop->request;
    char *head;
    int rc;

    if (c->loop->closing) {
        close_conn(c);
        return false;
    }
    if (!left(&c->in))
        return false;

    head = c->in.data + c->in.pos;
    rc = pstrhttp__h1_scan(&c->scan, head, left(&c->in));
    if (rc == PSTRHTTP__H1_MORE)
        return false;
    timer_off(c);
    c->fresh = false;
    if (!rc)
        rc = pstrhttp__h1_parse(
            req, head + c->scan.start, c->scan.pos - c->scan.start
        );
    if (rc) {
        refuse(c, rc);
        return true;
    }

    c->minor = req->minor;
    c->keepAlive = req->keepAlive;
    c->expect = req->expect;
    c->chunked = req->chunked;
    c->bodyLeft = req->hasLength ? req->length : 0;
    c->bodyDone = !c->chunked && !c->bodyLeft;
    c->discarded = 0;
    memset(&c->decoder, 0, sizeof(c->decoder));
    if (c->bodyDone)
        c->expect = false;

    /* The exchange copies the request. */
    c->ctx = begin(c, req);
    c->in.pos += c->scan.pos;
    pstrhttp__h1_scan_init(&c->scan, c->loop->h->maxHeaders);
    if (!c->ctx) {
        refuse(c, 503);
        return true;
    }
    return run(c);
}

/* Takes the next piece of the request body from the input, which isn't
   empty. Returns 0, or 400 if the framing is broken. */
static int body_next(struct conn *c, const char **data, size_t *length) {
    const char *in = c->in.data + c->in.pos;
    size_t n = left(&c->in), used;
    int rc;

    if (c->chunked) {
        rc = pstrhttp__h1_chunked_next(&c->decoder, in, n, &used, data, length);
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

static bool step_body(struct conn *c) {
    const char *data;
    size_t n;

    while (!c->bodyDone) {
        if (!left(&c->in))
            return false;
        if (body_next(c, &data, &n)) {
            abort_exchange(c);
            refuse(c, 400);
            return true;
        }
        /* A failure is raised by the pipeline; the rest is drained after
           the response. */
        if (n && pstrhttp__exchange_body(c->ctx, data, n))
            return run(c);
    }
    pstrhttp__exchange_body(c->ctx, NULL, 0);
    return run(c);
}

/* Sends `*length` bytes of `data` at most and sets how many went out.
   Returns 1, 0 if the socket is full, or -1 if the client is gone. */
static int transmit(struct conn *c, const char *data, size_t *length) {
    pf_ssize_t n = pf_send(c->sock, data, *length, 0);

    *length = 0;
    if (n == PF_EAGAIN)
        return 0;
    if (n < 0)
        return -1;
    *length = (size_t)n;
    c->progress = true;
    c->budget = c->budget > *length ? c->budget - *length : 0;
    return 1;
}

/* Writes `c->out`. Returns like `transmit`, 1 once it is empty. */
static int flush(struct conn *c) {
    while (left(&c->out)) {
        size_t n = left(&c->out);
        int rc = transmit(c, c->out.data + c->out.pos, &n);

        if (rc <= 0)
            return rc;
        c->out.pos += n;
    }
    c->out.pos = c->out.length = 0;
    return 1;
}

static void linger(struct conn *c) {
    c->state = ST_LINGER;
    pf_shutdown(c->sock, PF_SHUT_WR);
}

/* The response is out. */
static void responded(struct conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;

    c->ctx = NULL;
    c->fd = -1;
    if (ctx)
        pstrhttp__exchange_done(ctx);

    if (c->keepAlive)
        c->state = c->bodyDone ? ST_HEAD : ST_DRAIN;
    else if (!c->bodyDone || left(&c->in))
        linger(c);
    else
        close_conn(c);
}

/* Queues the next chunk of the stream. Returns false to wait. */
static bool fill_stream(struct conn *c) {
    enum { SIZE_ROOM = 8 }; /* For the chunk size in front of the data */
    pstrhttp_stream_t *s = c->stream;
    size_t n;

    if (!reserve(server(c), &c->out, SIZE_ROOM + OUT_CHUNK + 2)) {
        close_conn(c);
        return false;
    }

    switch (pstrhttp__stream_pull(s, c->out.data + SIZE_ROOM, OUT_CHUNK, &n)) {
    case PSTRHTTP__PULL_DATA:
        c->out.pos = SIZE_ROOM;
        c->out.length = SIZE_ROOM + n;
        if (c->resChunked) {
            char size[SIZE_ROOM + 1];
            size_t k = (size_t)snprintf(size, sizeof(size), "%zx\r\n", n);

            c->out.pos -= k;
            memcpy(c->out.data + c->out.pos, size, k);
            memcpy(c->out.data + c->out.length, "\r\n", 2);
            c->out.length += 2;
        }
        return true;

    case PSTRHTTP__PULL_EOF:
        c->stream = NULL;
        if (c->resChunked)
            append(c, "0\r\n\r\n", 5); /* Fits, see above */
        return true;

    case PSTRHTTP__PULL_WAIT:
        /* Asleep first: a kick may come before `stream_sleep` returns. */
        c->state = ST_SLEEP;
        if (pstrhttp__stream_sleep(s))
            return false;
        c->state = ST_WRITE;
        return true;

    default:
        /* Cut short: the missing last chunk tells the client. */
        close_conn(c);
        return false;
    }
}

static bool step_write(struct conn *c) {
    for (;;) {
        int rc = flush(c);

        if (rc > 0 && c->dataLeft) {
            size_t n = c->dataLeft;

            rc = transmit(c, c->data, &n);
            c->data += n;
            c->dataLeft -= n;
        }
        if (rc < 0) {
            close_conn(c);
            return false;
        }
        if (!rc)
            return false;

        if (!c->dataLeft && !c->fdLeft && !c->stream) {
            if (left(&c->out))
                continue;
            responded(c);
            return true;
        }
        /* The socket still has room, so the poller comes right back. */
        if (!c->budget)
            return false;

        if (c->fdLeft && !fill_file(c)) {
            close_conn(c);
            return false;
        }
        if (c->stream && !fill_stream(c))
            return false;
    }
}

static bool step_continue(struct conn *c) {
    int rc = flush(c);

    if (rc < 0)
        close_conn(c);
    if (rc <= 0)
        return false;
    c->state = ST_BODY;
    return true;
}

static bool step_drain(struct conn *c) {
    const char *data;
    size_t n;

    while (!c->bodyDone) {
        size_t before = c->in.pos;

        if (!left(&c->in))
            return false;
        if (body_next(c, &data, &n))
            break;
        c->discarded += c->in.pos - before;
        if (c->discarded > DISCARD_MAX)
            break;
    }
    if (c->bodyDone)
        c->state = ST_HEAD;
    else
        linger(c);
    return true;
}

static void ws_release(void *data) { post(data); }

static bool step_upgrade(struct conn *c) {
    pstrhttp_t *srv = server(c);
    pstrhttp_ctx_t *ctx = c->ctx;
    struct buffer in;
    int rc = flush(c);

    if (rc < 0)
        close_conn(c);
    if (rc <= 0)
        return false;

    /* From here on the socket is the WebSocket thread's, and `c` may be
       posted at any time. */
    unregister(c);
    timer_off(c);
    buffer_free(srv, &c->out);
    in = c->in;
    memset(&c->in, 0, sizeof(c->in));
    c->ctx = NULL;
    c->state = ST_WS;
    pstrhttp__ws_attach(
        ctx, c->sock, in.data + in.pos, left(&in), ws_release, c
    );
    buffer_free(srv, &in);
    return false;
}

/* ------------------------------------------------------------------------ */
/* Connections                                                              */
/* ------------------------------------------------------------------------ */

/* Registers for what the state waits for, and sets its timer. */
static void arm(struct conn *c) {
    unsigned events = 0;
    pstrhttp_t *srv = server(c);

    switch (c->state) {
    case ST_HEAD:
        events = PF_POLL_IN;
        if (!left(&c->in)) {
            /* Idle: keep little memory. */
            c->in.pos = c->in.length = 0;
            if (c->in.capacity > BUFFER_MIN)
                buffer_free(srv, &c->in);
            if (c->out.capacity > BUFFER_MIN)
                buffer_free(srv, &c->out);
        }
        if (left(&c->in) || c->fresh) {
            if (c->timer != T_HEAD) /* For the whole head */
                timer_restart(c, T_HEAD);
        } else if (c->timer != T_IDLE) {
            timer_restart(c, T_IDLE);
        }
        break;

    case ST_BODY:
    case ST_DRAIN:
        events = PF_POLL_IN;
        timer_restart(c, T_BODY);
        break;

    case ST_LINGER:
        events = PF_POLL_IN;
        c->in.pos = c->in.length = 0;
        if (c->timer != T_LINGER)
            timer_restart(c, T_LINGER);
        break;

    case ST_CONTINUE:
    case ST_WRITE:
    case ST_UPGRADE:
        events = PF_POLL_OUT;
        if (c->timer != T_WRITE || c->progress)
            timer_restart(c, T_WRITE);
        c->progress = false;
        break;

    case ST_PARKED:
    case ST_SLEEP:
        timer_off(c);
        if (!c->eof && left(&c->in) < PARKED_MAX)
            events = PF_POLL_IN;
        break;

    default:
        return;
    }

    /* Unregistered after a hang-up: the next write fails and closes. */
    if (c->pollId > 0 && c->events != events) {
        c->events = events;
        pf_poller_modify(&c->loop->poller, c->pollId, events);
    }
}

/* Runs steps until one has to wait. */
static void advance(struct conn *c) {
    bool more = true;

    c->budget = WRITE_BUDGET;
    while (more) {
        switch (c->state) {
        case ST_HEAD:
            more = step_head(c);
            break;
        case ST_BODY:
            more = step_body(c);
            break;
        case ST_CONTINUE:
            more = step_continue(c);
            break;
        case ST_WRITE:
            more = step_write(c);
            break;
        case ST_DRAIN:
            more = step_drain(c);
            break;
        case ST_UPGRADE:
            more = step_upgrade(c);
            break;
        default:
            more = false;
            break;
        }
    }
    arm(c);
}

/* The client closed its side, or the connection broke (`gone`). */
static void lost(struct conn *c, bool gone) {
    if (c->state != ST_PARKED && c->state != ST_SLEEP) {
        close_conn(c);
        return;
    }
    if (detach(c))
        return;
    c->eof = true;
    if (gone)
        unregister(c); /* Or it would be reported forever */
    else
        arm(c);
}

static void on_input(struct conn *c) {
    size_t room = BUFFER_MIN / 2;
    pf_ssize_t n;

    if (c->state == ST_BODY && (c->chunked || c->bodyLeft > BUFFER_MIN))
        room = BODY_CHUNK;
    if (!reserve(server(c), &c->in, room)) {
        if (c->state == ST_PARKED || c->state == ST_SLEEP)
            lost(c, true);
        else
            close_conn(c);
        return;
    }

    n = pf_recv(
        c->sock, c->in.data + c->in.length, c->in.capacity - c->in.length, 0
    );
    if (n == PF_EAGAIN)
        return;
    if (n <= 0) {
        lost(c, n < 0);
        return;
    }
    c->in.length += (size_t)n;

    if (c->state == ST_PARKED || c->state == ST_SLEEP)
        arm(c);
    else
        advance(c);
}

static void on_event(struct conn *c, unsigned events) {
    if (c->events & PF_POLL_IN) {
        if (events & (PF_POLL_IN | PF_POLL_HUP | PF_POLL_ERR))
            on_input(c);
    } else if (c->state == ST_PARKED || c->state == ST_SLEEP) {
        if (events & (PF_POLL_HUP | PF_POLL_ERR))
            lost(c, true);
    } else {
        advance(c); /* Writes, or finds out that it can't */
    }
}

/* Starts serving a new connection on its loop. */
static void adopt(struct conn *c) {
    struct loop *l = c->loop;

    listpush(conns(l), c);
    c->state = ST_HEAD;
    c->pollId = pf_poller_add_socket(&l->poller, c->sock, PF_POLL_IN, c);
    if (c->pollId <= 0) {
        close_conn(c);
        return;
    }
    c->events = PF_POLL_IN;
    if (l->closing)
        close_conn(c);
    else
        arm(c);
}

/* Takes the mail: what other threads did to connections of this loop. */
static void on_mail(struct conn *c) {
    switch (c->state) {
    case ST_NEW:
        adopt(c);
        break;
    case ST_PARKED:
        run(c);
        advance(c);
        break;
    case ST_SLEEP:
        c->state = ST_WRITE;
        advance(c);
        break;
    case ST_WS:
        close_conn(c);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------ */
/* Accepting (loop 0)                                                       */
/* ------------------------------------------------------------------------ */

static void listen_set(struct http1 *h, bool on) {
    if (h->accepting != on) {
        h->accepting = on;
        pf_poller_modify(&h->loops[0].poller, h->listenId, on ? PF_POLL_IN : 0);
    }
}

/* True if there is room for one more connection. If not, whoever closes
   one wakes loop 0. */
static bool have_room(struct http1 *h) {
    size_t max = h->srv->opt.limits.maxConnections;

    if (!max || PF_ATOMIC_LOAD(&h->count) < max)
        return true;
    PF_ATOMIC_STORE(&h->full, 1);
    if (PF_ATOMIC_LOAD(&h->count) >= max)
        return false;
    PF_ATOMIC_STORE(&h->full, 0);
    return true;
}

static void new_conn(
    struct http1 *h, pf_socket_t sock, const pf_sockaddr_t *peer
) {
    struct conn *c = pstrhttp__alloc(h->srv, sizeof(*c)); /* Zeroed */

    if (!c) {
        pf_socket_close(sock);
        return;
    }
    pstrhttp__address_text(&peer->u.sa, c->address, sizeof(c->address));
    if (!address_enter(h, c->address)) {
        pf_socket_close(sock);
        pstrhttp__free(h->srv, c, sizeof(*c));
        return;
    }
    PF_ATOMIC_FETCH_ADD(&h->count, 1);

    /* Responses go out whole: waiting for more only adds latency. */
    pf_socket_set_nodelay(sock, true);

    c->sock = sock;
    c->fd = -1;
    c->fresh = true;
    c->timer = T_NONE;
    pstrhttp__h1_scan_init(&c->scan, h->maxHeaders);
    c->loop = &h->loops[h->next];
    h->next = (h->next + 1) % h->loopCount;
    c->state = ST_NEW;
    if (c->loop == &h->loops[0])
        adopt(c);
    else
        post(c);
}

static void accept_all(struct http1 *h) {
    for (int i = 0; i < ACCEPTS_PER_EVENT; i++) {
        pf_sockaddr_t peer;
        pf_socket_t sock;
        int rc;

        if (!have_room(h)) {
            listen_set(h, false);
            return;
        }

        rc = pf_accept(h->listen, &sock, &peer, PF_SOCK_NONBLOCK);
        if (rc == PF_EAGAIN)
            return;
        if (rc == PF_ECONNABORTED)
            continue;
        if (rc) {
            /* Out of descriptors or memory, most likely. The connection
               stays queued, so without a pause this would spin. */
            pstrhttp__log(
                h->srv,
                PSTRHTTP_LOG_ERROR,
                "http1: can't accept connections: %s",
                pf_strerror(rc)
            );
            h->pauseUntil = pf_time_ns() + ACCEPT_PAUSE_NS;
            listen_set(h, false);
            return;
        }
        new_conn(h, sock, &peer);
    }
}

/* Starts accepting again once the reason to pause is gone. */
static void accept_resume(struct http1 *h) {
    if (h->accepting)
        return;
    if (h->pauseUntil) {
        if (pf_time_ns() < h->pauseUntil)
            return;
        h->pauseUntil = 0;
    }
    if (have_room(h)) {
        PF_ATOMIC_STORE(&h->full, 0);
        listen_set(h, true);
    }
}

/* ------------------------------------------------------------------------ */
/* Loop                                                                     */
/* ------------------------------------------------------------------------ */

static void expire(struct conn *c) {
    switch (c->timer) {
    case T_HEAD:
        timer_off(c);
        if (left(&c->in)) {
            refuse(c, 408);
            advance(c);
        } else {
            close_conn(c);
        }
        break;
    case T_BODY:
        timer_off(c);
        if (c->state == ST_BODY) {
            abort_exchange(c);
            refuse(c, 408);
            advance(c);
        } else {
            close_conn(c);
        }
        break;
    default:
        close_conn(c);
        break;
    }
}

/* Expires timers. Returns the time left to the next one, -1 for none. */
static int64_t run_timers(struct loop *l) {
    uint64_t now = pf_time_ns(), next = UINT64_MAX;

    for (int t = 0; t < T_COUNT; t++) {
        struct conn *c;

        while ((c = listfirst(timers(l, t))) && c->deadline <= now)
            expire(c);
    }
    for (int t = 0; t < T_COUNT; t++) {
        struct conn *c = listfirst(timers(l, t));

        if (c && c->deadline < next)
            next = c->deadline;
    }
    if (next == UINT64_MAX)
        return -1;
    return next > now ? (int64_t)(next - now) : 0;
}

static void begin_shutdown(struct loop *l) {
    struct http1 *h = l->h;

    l->closing = true;
    l->closingSince = pf_time_ns();

    if (l == h->loops) {
        pf_poller_remove(&l->poller, h->listenId);
        h->listenId = 0;
        pstrhttp__ws_going_away(h->srv);
        PF_ATOMIC_STORE(&h->acceptorDone, 1);
        for (size_t i = 1; i < h->loopCount; i++)
            pf_poller_wake(&h->loops[i].poller);
    }

    /* Nothing was promised to these. */
    LISTFOREACH_SAFE(conns(l), c) {
        if (c->state == ST_HEAD || c->state == ST_DRAIN)
            close_conn(c);
    }
}

/* Past the stop timeout, closes everything that can be. Repeated until
   nothing is left: a running step may still suspend. */
static void force_shutdown(struct loop *l) {
    pstrhttp_t *srv = l->h->srv;
    unsigned timeout = pstrhttp__stop_timeout(srv);

    if (listisempty(conns(l)) || timeout == PSTRHTTP__NO_STOP
        || pf_time_ns() - l->closingSince < (uint64_t)timeout * 1000000)
        return;

    pstrhttp__ws_abort(srv);
    LISTFOREACH_SAFE(conns(l), c) {
        if (c->state == ST_PARKED || c->state == ST_SLEEP)
            detach(c);
        else if (c->state != ST_WS)
            close_conn(c);
    }
}

static void loop_serve(struct loop *l) {
    struct http1 *h = l->h;
    bool acceptor = l == h->loops;
    pf_poll_event_t ev[EVENTS_MAX];
    int64_t timeout = -1;

    for (;;) {
        bool last;
        struct conn *c;
        int n;

        n = pf_poller_wait_ns(&l->poller, ev, EVENTS_MAX, timeout);
        for (int i = 0; i < n; i++) {
            if (!ev[i].id)
                continue;
            c = ev[i].data;
            if (!c)
                accept_all(h);
            else if (c->pollId == ev[i].id)
                on_event(c, ev[i].events);
        }

        /* Read before the mail: new connections sent before it was set
           are in the mailbox by now. */
        last = PF_ATOMIC_LOAD(&h->acceptorDone);
        while ((c = mpsctryrecv(mail(l))))
            on_mail(c);

        if (acceptor && PF_ATOMIC_LOAD(&h->stop))
            last = true;
        if (last && !l->closing)
            begin_shutdown(l);
        if (l->closing)
            force_shutdown(l);
        else if (acceptor)
            accept_resume(h);

        timeout = run_timers(l);
        if (l->closing && (timeout < 0 || timeout > (int64_t)SHUTDOWN_TICK_NS))
            timeout = (int64_t)SHUTDOWN_TICK_NS;
        if (acceptor && h->pauseUntil
            && (timeout < 0 || timeout > (int64_t)ACCEPT_PAUSE_NS))
            timeout = (int64_t)ACCEPT_PAUSE_NS;

        /* Freed only now: events of this batch can't see them. */
        while ((c = listshift(graveyard(l))))
            pstrhttp__free(h->srv, c, sizeof(*c));

        if (last && listisempty(conns(l)))
            return;
    }
}

static int loop_main(void *arg) {
    loop_serve(arg);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

static void http1_destroy(pstrhttp_t *srv) {
    struct http1 *h = srv->backendData;

    if (!h)
        return;

    for (size_t i = 0; h->loops && i < h->loopCount; i++) {
        struct loop *l = &h->loops[i];

        /* A thread whose mail was read already may still be leaving. */
        while (PF_ATOMIC_LOAD(&l->senders))
            pf_thrd_yield();
        if (l->hasPoller)
            pf_poller_free(&l->poller);
    }
    pstrhttp__free(srv, h->loops, h->loopCount * sizeof(*h->loops));
    if (h->addresses)
        dictfree(h->addresses);
    if (h->ownsListen)
        pf_socket_close(h->listen);
    pf_mtx_destroy(&h->addressLock);
    pstrhttp__free(srv, h, sizeof(*h));
    srv->backendData = NULL;
}

static uint64_t duration(unsigned ms, unsigned fallback) {
    return (uint64_t)(ms ? ms : fallback) * 1000000;
}

static int http1_create(pstrhttp_t *srv) {
    const struct pstrhttp_limits *lim = &srv->opt.limits;
    struct http1 *h;
    int rc;

    h = pstrhttp__alloc(srv, sizeof(*h));
    if (!h)
        return ENOMEM;
    h->srv = srv;
    h->listen = PF_SOCKET_INVALID;
    if (pf_mtx_init(&h->addressLock, pf_mtx_plain) != pf_thrd_success) {
        pstrhttp__free(srv, h, sizeof(*h));
        return ENOMEM;
    }
    srv->backendData = h;

    h->maxHeaders = lim->maxHeaders ? lim->maxHeaders : DEFAULT_MAX_HEADERS;
    h->durations[T_HEAD] = duration(lim->headerTimeoutMs, DEFAULT_HEADER_MS);
    h->durations[T_BODY] = duration(lim->bodyTimeoutMs, DEFAULT_BODY_MS);
    h->durations[T_IDLE] = duration(lim->idleTimeoutMs, DEFAULT_IDLE_MS);
    h->durations[T_WRITE] = duration(WRITE_MS, 0);
    h->durations[T_LINGER] = duration(LINGER_MS, 0);
    PF_ATOMIC_STORE(&h->stop, 0);
    PF_ATOMIC_STORE(&h->acceptorDone, 0);
    PF_ATOMIC_STORE(&h->count, 0);
    PF_ATOMIC_STORE(&h->full, 0);

    rc = ENOMEM;
    if (lim->maxPerAddress) {
        h->hashKey[0] = pf_random_u64();
        h->hashKey[1] = pf_random_u64();
        h->addresses = dictnew(
            struct address, size_t, address_hash, address_eq, srv->allocator
        );
        if (!h->addresses)
            goto fail;
        dictcontext(h->addresses, h->hashKey);
    }

    h->loopCount = srv->opt.ioThreads ? srv->opt.ioThreads : 1;
    h->loops = pstrhttp__alloc(srv, h->loopCount * sizeof(*h->loops));
    if (!h->loops)
        goto fail;
    for (size_t i = 0; i < h->loopCount; i++) {
        struct loop *l = &h->loops[i];

        l->h = h;
        mpscinit(struct conn, mail, &l->mail);
        PF_ATOMIC_STORE(&l->senders, 0);
        listinit(struct conn, link, &l->conns);
        listinit(struct conn, link, &l->graveyard);
        for (int t = 0; t < T_COUNT; t++)
            listinit(struct conn, timerLink, &l->timers[t]);
        rc = pf_errno(pf_poller_init(&l->poller, srv->allocator));
        if (rc)
            goto fail;
        l->hasPoller = true;
    }

    rc = pstrhttp__listen(srv, &h->listen, &h->ownsListen, &h->port);
    if (rc)
        goto fail;
    rc = pf_errno(pf_socket_set_nonblocking(h->listen, true));
    if (rc)
        goto fail;
    rc = pf_poller_add_socket(&h->loops[0].poller, h->listen, PF_POLL_IN, NULL);
    if (rc < 0) {
        rc = pf_errno(rc);
        goto fail;
    }
    h->listenId = rc;
    h->accepting = true;
    return 0;

fail:
    http1_destroy(srv);
    return rc;
}

static void join_from(struct http1 *h, size_t first) {
    for (size_t i = first; i < h->loopCount; i++) {
        if (h->loops[i].hasThread) {
            pf_thrd_join(h->loops[i].thread, NULL);
            h->loops[i].hasThread = false;
        }
    }
}

/* Starts the threads of the loops from `first` on. */
static int spawn_from(struct http1 *h, size_t first) {
    /* Loop 0 last: it must not serve if another one fails. */
    for (size_t i = h->loopCount; i-- > first;) {
        struct loop *l = &h->loops[i];

        if (pf_thrd_create(&l->thread, loop_main, l) == pf_thrd_success) {
            l->hasThread = true;
            continue;
        }

        PF_ATOMIC_STORE(&h->acceptorDone, 1);
        for (size_t k = i + 1; k < h->loopCount; k++)
            pf_poller_wake(&h->loops[k].poller);
        join_from(h, i + 1);
        PF_ATOMIC_STORE(&h->acceptorDone, 0);
        for (size_t k = i + 1; k < h->loopCount; k++)
            h->loops[k].closing = false;
        return EAGAIN;
    }
    return 0;
}

static int http1_run(pstrhttp_t *srv) {
    struct http1 *h = srv->backendData;
    int rc = spawn_from(h, 1);

    if (rc)
        return rc;
    loop_serve(&h->loops[0]);
    join_from(h, 1);
    return 0;
}

static int http1_start(pstrhttp_t *srv) {
    return spawn_from(srv->backendData, 0);
}

static void http1_stop(pstrhttp_t *srv) {
    struct http1 *h = srv->backendData;
    int saved = errno;

    /* Async-signal-safe: a lock-free atomic and one write. Loop 0 tells
       the others; while stopping, every loop polls the timeout. */
    PF_ATOMIC_STORE(&h->stop, 1);
    pf_poller_wake(&h->loops[0].poller);
    errno = saved;
}

static void http1_join(pstrhttp_t *srv) { join_from(srv->backendData, 0); }

static int http1_port(const pstrhttp_t *srv) {
    const struct http1 *h = srv->backendData;
    return h ? h->port : 0;
}

const struct pstrhttp__backend pstrhttp__backend_http1 = {
    .name = "http1",
    .id = PSTRHTTP_BACKEND_HTTP1,
    .caps = PSTRHTTP__CAP_SUSPEND | PSTRHTTP__CAP_SOCKET | PSTRHTTP__CAP_FD
        | PSTRHTTP__CAP_STREAM | PSTRHTTP__CAP_WS,
    .create = http1_create,
    .destroy = http1_destroy,
    .run = http1_run,
    .start = http1_start,
    .stop = http1_stop,
    .join = http1_join,
    .port = http1_port,
    .send = http1_send,
    .park = http1_park,
    .unpark = http1_post,
    .kick = http1_post,
    .upgrade = http1_upgrade,
};
