/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Event loop for the backends that speak a protocol themselves, see
    loop.h.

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
        REPLY     writing something small besides a response (`100
                  Continue`), then back to HEAD or BODY
        PARKED    waiting for `unpark`
        WRITE     writing the response, then DRAIN, HEAD or LINGER
        SLEEP     in the middle of a streamed response: waiting for `kick`
        DRAIN     dropping what is left of a body nobody read
        UPGRADE   writing the 101, then WS
        WS        the WebSocket thread has the socket, until it releases it
        LINGER    no more output: dropping input for a moment, as closing
                  with unread input could destroy the response on its way

    `exchange_run` only happens in `pstrhttp__conn_run`; the calls it makes
    back (`send`, `park`, `upgrade`) just prepare the next state. The
    exchange lives until its response is written, so bodies aren't copied
    unless the wire frames them. The protocol itself is the wire's: where
    requests and bodies begin and end, and what responses look like.

    While parked or asleep the connection still reads (into the input
    buffer, up to a limit) to notice a client that leaves, or a wire that
    says so: a suspended exchange is then cancelled and a stream closed at
    once. A client that only shuts down its sending side looks the same,
    and is treated the same.

    Timers: every kind has one fixed duration, so a list per kind is
    sorted by itself, with O(1) updates.

    Shutdown: loop 0 stops accepting and tells the others. Each loop
    closes connections that aren't in an exchange, then lets the rest
    finish; past the stop timeout it cancels or closes them. A loop ends
    once it has no connections and no more can arrive.
*/

#include "loop.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/io.h>
#include <cpolyfill/random.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/hash.h>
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

/** Key of `loops.addresses`. */
struct address {
    char text[48];
};

typedef list(struct pstrhttp__conn, link) conn_list;
typedef list(struct pstrhttp__conn, timerLink) timer_list;
typedef mpsc(struct pstrhttp__conn, mail) mailbox;

struct pstrhttp__loops {
    pstrhttp_t *srv;
    const struct pstrhttp__wire *wire;
    void *data; /** The backend's */
    struct pstrhttp__loop *loops;
    size_t loopCount;

    uint64_t durations[PSTRHTTP__T_COUNT]; /** ns */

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

static conn_list conns(struct pstrhttp__loop *l) {
    return (conn_list)&l->conns;
}
static conn_list graveyard(struct pstrhttp__loop *l) {
    return (conn_list)&l->graveyard;
}
static timer_list timers(struct pstrhttp__loop *l, enum pstrhttp__timer t) {
    return (timer_list)&l->timers[t];
}
static mailbox mail(struct pstrhttp__loop *l) { return (mailbox)&l->mail; }

static pstrhttp_t *server(const struct pstrhttp__conn *c) {
    return c->loop->srv;
}

static const struct pstrhttp__wire *wire(const struct pstrhttp__conn *c) {
    return c->loop->wire;
}

static int pf_errno(int code) { return code ? pf_error_to_errno(code) : 0; }

/* ------------------------------------------------------------------------ */
/* Buffers                                                                  */
/* ------------------------------------------------------------------------ */

static void buffer_free(pstrhttp_t *srv, struct pstrhttp__buffer *b) {
    pstrhttp__free(srv, b->data, b->capacity);
    memset(b, 0, sizeof(*b));
}

bool pstrhttp__reserve(
    pstrhttp_t *srv, struct pstrhttp__buffer *b, size_t room
) {
    size_t used = pstrhttp__left(b), capacity = b->capacity;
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

bool pstrhttp__conn_append(
    struct pstrhttp__conn *c, const char *data, size_t length
) {
    if (!pstrhttp__reserve(server(c), &c->out, length))
        return false;
    if (length)
        memcpy(c->out.data + c->out.length, data, length);
    c->out.length += length;
    return true;
}

bool pstrhttp__conn_string(struct pstrhttp__conn *c, const char *s) {
    return pstrhttp__conn_append(c, s, strlen(s));
}

bool pstrhttp__conn_printf(struct pstrhttp__conn *c, const char *format, ...) {
    char text[128];
    va_list ap;
    int n;

    va_start(ap, format);
    n = vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < sizeof(text)
        && pstrhttp__conn_append(c, text, (size_t)n);
}

/* ------------------------------------------------------------------------ */
/* Mailbox and timers                                                       */
/* ------------------------------------------------------------------------ */

/* Hands `c` to its loop, from any thread. */
static void post(struct pstrhttp__conn *c) {
    struct pstrhttp__loop *l = c->loop; /* `c` isn't ours after the send */

    PF_ATOMIC_FETCH_ADD(&l->senders, 1);
    mpscsend(mail(l), c);
    pf_poller_wake(&l->poller);
    PF_ATOMIC_FETCH_SUB(&l->senders, 1);
}

void pstrhttp__conn_timer_off(struct pstrhttp__conn *c) {
    if (c->timer != PSTRHTTP__T_NONE) {
        listremove(timers(c->loop, c->timer), c);
        c->timer = PSTRHTTP__T_NONE;
    }
}

static void timer_restart(struct pstrhttp__conn *c, enum pstrhttp__timer t) {
    pstrhttp__conn_timer_off(c);
    c->timer = t;
    c->deadline = pf_time_ns() + c->loop->h->durations[t];
    listpush(timers(c->loop, t), c);
}

/* ------------------------------------------------------------------------ */
/* Closing                                                                  */
/* ------------------------------------------------------------------------ */

static iter_hash_t address_hash(const void *key, void *user) {
    return (iter_hash_t)iter_siphash(user, key, sizeof(struct address));
}

static int address_eq(const void *a, const void *b, void *user) {
    (void)user;
    return memcmp(a, b, sizeof(struct address)) == 0;
}

/* Counts a connection of `address`; false if there are too many. */
static bool address_enter(struct pstrhttp__loops *h, const char *text) {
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

static void address_leave(struct pstrhttp__loops *h, const char *text) {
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

static void unregister(struct pstrhttp__conn *c) {
    if (c->pollId > 0)
        pf_poller_remove(&c->loop->poller, c->pollId);
    c->pollId = 0;
    c->events = 0;
}

/* Ends an exchange that got no response, or not all of it. */
static void abort_exchange(struct pstrhttp__conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;

    if (ctx) {
        c->ctx = NULL;
        pstrhttp__exchange_aborted(ctx);
        pstrhttp__exchange_done(ctx);
    }
}

void pstrhttp__conn_close(struct pstrhttp__conn *c) {
    struct pstrhttp__loop *l = c->loop;
    struct pstrhttp__loops *h = l->h;

    if (c->state == PSTRHTTP__CONN_CLOSED)
        return;
    c->state = PSTRHTTP__CONN_CLOSED;
    abort_exchange(c);
    pstrhttp__conn_timer_off(c);
    unregister(c);
    pf_socket_close(c->sock);
    buffer_free(h->srv, &c->in);
    buffer_free(h->srv, &c->out);
    buffer_free(h->srv, &c->extra);
    listremove(conns(l), c);
    listpush(graveyard(l), c);

    address_leave(h, c->address);
    PF_ATOMIC_FETCH_SUB(&h->count, 1);
    if (PF_ATOMIC_LOAD(&h->full))
        pf_poller_wake(&h->loops[0].poller);
}

/* Closes a parked or sleeping connection, if nobody is waking it up yet.
   Otherwise it stays, aborted, until its mail arrives. */
static bool detach(struct pstrhttp__conn *c) {
    if (c->state == PSTRHTTP__CONN_PARKED) {
        if (!pstrhttp__exchange_cancel(c->ctx))
            return false;
        c->ctx = NULL; /* The user's until `pstrhttp_resume` */
    } else if (!pstrhttp__stream_close(c->stream)) {
        return false;
    }
    pstrhttp__conn_close(c);
    return true;
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

bool pstrhttp__conn_field(struct pstrhttp__conn *c, const pstrhttp__header *h) {
    return pstrhttp__conn_append(c, pstrbuf(&h->name), pstrlen(&h->name))
        && pstrhttp__conn_append(c, ": ", 2)
        && pstrhttp__conn_append(c, pstrbuf(&h->value), pstrlen(&h->value))
        && pstrhttp__conn_append(c, "\r\n", 2);
}

bool pstrhttp__conn_length(struct pstrhttp__conn *c) {
    const pstrhttp_ctx_t *ctx = c->ctx;
    uint64_t length = ctx->resFd >= 0 ? ctx->resLength : pstrlen(&ctx->resBody);

    /* HEAD responses announce the body of GET. */
    if (ctx->streaming || ctx->status == 204 || ctx->status == 304)
        return true;
    return pstrhttp__conn_printf(
        c, "Content-Length: %llu\r\n", (unsigned long long)length
    );
}

void pstrhttp__conn_refuse(struct pstrhttp__conn *c, int status) {
    c->keepAlive = false;
    c->bodyDone = false;
    c->state = PSTRHTTP__CONN_WRITE;
    if (!wire(c)->refusal(c, status))
        pstrhttp__conn_close(c);
}

bool pstrhttp__conn_reusable(const struct pstrhttp__conn *c) {
    if (!c->keepAlive || c->eof || c->loop->closing)
        return false;
    if (c->bodyDone)
        return true;
    /* A client still waiting for `100 Continue` may or may not send the
       body now. Otherwise drop what is left, if it isn't much; an unknown
       size shows later. */
    return !c->expect && (c->unsized || c->bodyLeft <= DISCARD_MAX);
}

/* Makes room for a piece of a body of up to OUT_CHUNK bytes behind what is
   queued, and returns where it goes, or NULL without memory. */
static char *piece_begin(struct pstrhttp__conn *c, size_t n) {
    size_t room = c->framed ? PSTRHTTP__FRAME_ROOM : 0;

    if (!pstrhttp__reserve(server(c), &c->out, room + n))
        return NULL;
    return c->out.data + c->out.length + room;
}

/* Queues the `n` bytes written there. */
static bool piece_end(struct pstrhttp__conn *c, size_t n) {
    if (!c->framed) {
        c->out.length += n;
        return true;
    }
    c->out.length += PSTRHTTP__FRAME_ROOM + n;
    return wire(c)->frame(c, n);
}

/* Queues the next piece of a body in memory. */
static bool fill_data(struct pstrhttp__conn *c) {
    size_t n = c->dataLeft < OUT_CHUNK ? c->dataLeft : OUT_CHUNK;
    char *out = piece_begin(c, n);

    if (!out)
        return false;
    memcpy(out, c->data, n);
    c->data += n;
    c->dataLeft -= n;
    return piece_end(c, n);
}

/* Queues the next piece of the file, for `frame` or behind the head. */
static bool fill_file(struct pstrhttp__conn *c) {
    size_t n = c->fdLeft < OUT_CHUNK ? (size_t)c->fdLeft : OUT_CHUNK;
    char *out = piece_begin(c, n);
    pf_ssize_t got;

    if (!out)
        return false;
    got = pf_pread(c->fd, out, n, (pf_off_t)c->fdOffset);
    if (got <= 0)
        return false; /* An error, or the file got shorter */
    c->fdOffset += (uint64_t)got;
    c->fdLeft -= (uint64_t)got;
    return piece_end(c, (size_t)got);
}

/* Ends a framed body once nothing is left of it. */
static bool fill_end(struct pstrhttp__conn *c) {
    if (!c->framed || c->dataLeft || c->fdLeft || c->stream)
        return true;
    c->framed = false;
    return wire(c)->finish(c);
}

int pstrhttp__loops_send(pstrhttp_ctx_t *ctx) {
    struct pstrhttp__conn *c = ctx->conn;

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

    if (!wire(c)->response(c))
        goto fail;

    c->state = PSTRHTTP__CONN_WRITE;
    if (!pstrhttp__response_has_body(ctx)) {
        /* The head is all there is */
    } else if (ctx->streaming) {
        c->stream = ctx->stream;
    } else if (ctx->resFd >= 0) {
        c->fd = ctx->resFd;
        c->fdOffset = ctx->resOffset;
        c->fdLeft = ctx->resLength;
        /* Like bodies in memory below. */
        if (c->fdLeft && (c->framed || c->fdLeft <= OUT_CHUNK) && !fill_file(c))
            goto fail;
    } else {
        c->data = pstrbuf(&ctx->resBody);
        c->dataLeft = pstrlen(&ctx->resBody);
        /* Small bodies go out in one packet with the head. */
        if (c->dataLeft && (c->framed || c->dataLeft <= OUT_CHUNK)
            && !fill_data(c))
            goto fail;
    }
    if (fill_end(c))
        return 0;

fail:
    c->ctx = NULL;
    c->fd = -1;
    c->state = PSTRHTTP__CONN_FAILED;
    pstrhttp__exchange_done(ctx);
    return ENOMEM;
}

int pstrhttp__loops_park(pstrhttp_ctx_t *ctx) {
    struct pstrhttp__conn *c = ctx->conn;

    c->state = PSTRHTTP__CONN_PARKED;
    return 0;
}

/* Unparked by whoever resumed the exchange, or kicked by a writer. */
void pstrhttp__loops_post(pstrhttp_ctx_t *ctx) { post(ctx->conn); }

/* ------------------------------------------------------------------------ */
/* Steps: each returns true if the next one can run, false to wait          */
/* ------------------------------------------------------------------------ */

bool pstrhttp__conn_run(struct pstrhttp__conn *c) {
    /* Sets the next state through `send`, `park` or `upgrade`, or needs
       the body. */
    c->state = PSTRHTTP__CONN_RUN;
    if (pstrhttp__exchange_run(c->ctx) == PSTRHTTP__RUN_BODY) {
        c->state = PSTRHTTP__CONN_BODY;
        if (c->expect && !pstrhttp__left(&c->in)) {
            c->state = PSTRHTTP__CONN_REPLY;
            c->next = PSTRHTTP__CONN_BODY;
            if (!wire(c)->interim(c))
                pstrhttp__conn_close(c);
        }
        c->expect = false;
    } else if (
        c->state == PSTRHTTP__CONN_RUN || c->state == PSTRHTTP__CONN_FAILED
    ) {
        pstrhttp__conn_close(c);
    }
    return true;
}

static bool step_head(struct pstrhttp__conn *c) {
    if (c->loop->closing) {
        pstrhttp__conn_close(c);
        return false;
    }
    if (!pstrhttp__left(&c->in))
        return false;

    c->discarded = 0;
    if (wire(c)->head(c))
        return true;
    if (c->state != PSTRHTTP__CONN_HEAD || !pstrhttp__left(&c->out))
        return false;
    c->state = PSTRHTTP__CONN_REPLY;
    c->next = PSTRHTTP__CONN_HEAD;
    return true;
}

static bool step_body(struct pstrhttp__conn *c) {
    const char *data;
    size_t n;

    while (!c->bodyDone) {
        int rc;

        if (!pstrhttp__left(&c->in))
            return false;
        data = NULL;
        n = 0;
        rc = wire(c)->body(c, &data, &n);
        if (rc == PSTRHTTP__WIRE_MORE)
            return false;
        if (rc == PSTRHTTP__WIRE_GONE) {
            pstrhttp__conn_close(c);
            return false;
        }
        if (rc) {
            abort_exchange(c);
            pstrhttp__conn_refuse(c, rc);
            return true;
        }
        /* A failure is raised by the pipeline; the rest is drained after
           the response. */
        if (n && pstrhttp__exchange_body(c->ctx, data, n))
            return pstrhttp__conn_run(c);
    }
    pstrhttp__exchange_body(c->ctx, NULL, 0);
    return pstrhttp__conn_run(c);
}

/* Accounts for the result `n` of a send and sets how many bytes went out.
   Returns 1, 0 if the socket is full, or -1 if the client is gone. */
static int transmitted(struct pstrhttp__conn *c, pf_ssize_t n, size_t *length) {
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

/* Sends `*length` bytes of `data` at most; results of `transmitted`. */
static int transmit(
    struct pstrhttp__conn *c, const char *data, size_t *length
) {
    return transmitted(c, pf_send(c->sock, data, *length, 0), length);
}

/* Sends a part of the file, without going through `c->out`. Returns like
   `transmit`, also -1 if the file can't be read or got shorter. */
static int transmit_file(struct pstrhttp__conn *c) {
    size_t n = c->fdLeft < WRITE_BUDGET ? (size_t)c->fdLeft : WRITE_BUDGET;
    pf_ssize_t sent = pf_sendfile(c->sock, c->fd, (pf_off_t)c->fdOffset, n);
    int rc;

    if (!sent)
        return -1;
    rc = transmitted(c, sent, &n);
    c->fdOffset += n;
    c->fdLeft -= n;
    return rc;
}

/* Writes `c->out`. Returns like `transmit`, 1 once it is empty. */
static int flush(struct pstrhttp__conn *c) {
    while (pstrhttp__left(&c->out)) {
        size_t n = pstrhttp__left(&c->out);
        int rc = transmit(c, c->out.data + c->out.pos, &n);

        if (rc <= 0)
            return rc;
        c->out.pos += n;
    }
    c->out.pos = c->out.length = 0;
    return 1;
}

static void linger(struct pstrhttp__conn *c) {
    c->state = PSTRHTTP__CONN_LINGER;
    pf_shutdown(c->sock, PF_SHUT_WR);
}

/* The response is out. */
static void responded(struct pstrhttp__conn *c) {
    pstrhttp_ctx_t *ctx = c->ctx;

    c->ctx = NULL;
    c->fd = -1;
    if (ctx)
        pstrhttp__exchange_done(ctx);

    if (c->keepAlive) {
        c->state = c->bodyDone ? PSTRHTTP__CONN_HEAD : PSTRHTTP__CONN_DRAIN;
        return;
    }

    /* The rest of the body may be here already: then nothing is unread. */
    c->state = PSTRHTTP__CONN_DRAIN;
    while (!c->bodyDone && pstrhttp__left(&c->in)) {
        const char *data;
        size_t n;

        if (wire(c)->body(c, &data, &n))
            break;
    }
    if (!c->bodyDone || pstrhttp__left(&c->in))
        linger(c);
    else
        pstrhttp__conn_close(c);
}

/* Queues the next piece of the stream, on an empty `out`. Returns false to
   wait, or if the connection is closed. */
static bool fill_stream(struct pstrhttp__conn *c) {
    pstrhttp_stream_t *s = c->stream;
    char *out = piece_begin(c, OUT_CHUNK);
    size_t n;

    if (!out) {
        pstrhttp__conn_close(c);
        return false;
    }

    switch (pstrhttp__stream_pull(s, out, OUT_CHUNK, &n)) {
    case PSTRHTTP__PULL_DATA:
        if (piece_end(c, n))
            return true;
        pstrhttp__conn_close(c);
        return false;

    case PSTRHTTP__PULL_EOF:
        c->stream = NULL;
        return true;

    case PSTRHTTP__PULL_WAIT:
        /* Asleep first: a kick may come before `stream_sleep` returns. */
        c->state = PSTRHTTP__CONN_SLEEP;
        if (pstrhttp__stream_sleep(s))
            return false;
        c->state = PSTRHTTP__CONN_WRITE;
        return true;

    default:
        /* Cut short: the missing end tells the client. */
        pstrhttp__conn_close(c);
        return false;
    }
}

static bool step_write(struct pstrhttp__conn *c) {
    for (;;) {
        int rc = flush(c);

        if (rc > 0 && c->dataLeft && !c->framed) {
            size_t n = c->dataLeft;

            rc = transmit(c, c->data, &n);
            c->data += n;
            c->dataLeft -= n;
        } else if (rc > 0 && c->fdLeft && !c->framed) {
            rc = transmit_file(c);
        }
        if (rc < 0) {
            pstrhttp__conn_close(c);
            return false;
        }
        if (!rc)
            return false;

        if (!c->dataLeft && !c->fdLeft && !c->stream) {
            if (pstrhttp__left(&c->out))
                continue;
            responded(c);
            return true;
        }
        /* The socket still has room, so the poller comes right back. */
        if (!c->budget)
            return false;

        if ((c->dataLeft && c->framed && !fill_data(c))
            || (c->fdLeft && c->framed && !fill_file(c))) {
            pstrhttp__conn_close(c);
            return false;
        }
        if (c->stream && !fill_stream(c))
            return false;
        if (!fill_end(c)) {
            pstrhttp__conn_close(c);
            return false;
        }
    }
}

static bool step_reply(struct pstrhttp__conn *c) {
    int rc = flush(c);

    if (rc < 0)
        pstrhttp__conn_close(c);
    if (rc <= 0)
        return false;
    c->state = c->next;
    return true;
}

static bool step_drain(struct pstrhttp__conn *c) {
    const char *data;
    size_t n;

    while (!c->bodyDone) {
        size_t before = c->in.pos;
        int rc;

        if (!pstrhttp__left(&c->in))
            return false;
        rc = wire(c)->body(c, &data, &n);
        if (rc == PSTRHTTP__WIRE_MORE)
            return false;
        if (rc)
            break;
        c->discarded += c->in.pos - before;
        if (c->discarded > DISCARD_MAX)
            break;
    }
    if (c->bodyDone)
        c->state = PSTRHTTP__CONN_HEAD;
    else
        linger(c);
    return true;
}

static void ws_release(void *data) { post(data); }

static bool step_upgrade(struct pstrhttp__conn *c) {
    pstrhttp_t *srv = server(c);
    pstrhttp_ctx_t *ctx = c->ctx;
    struct pstrhttp__buffer in;
    int rc = flush(c);

    if (rc < 0)
        pstrhttp__conn_close(c);
    if (rc <= 0)
        return false;

    /* From here on the socket is the WebSocket thread's, and `c` may be
       posted at any time. */
    unregister(c);
    pstrhttp__conn_timer_off(c);
    buffer_free(srv, &c->out);
    in = c->in;
    memset(&c->in, 0, sizeof(c->in));
    c->ctx = NULL;
    c->state = PSTRHTTP__CONN_WS;
    pstrhttp__ws_attach(
        ctx, c->sock, in.data + in.pos, pstrhttp__left(&in), ws_release, c
    );
    buffer_free(srv, &in);
    return false;
}

/* ------------------------------------------------------------------------ */
/* Connections                                                              */
/* ------------------------------------------------------------------------ */

/* Registers for what the state waits for, and sets its timer. */
static void arm(struct pstrhttp__conn *c) {
    unsigned events = 0;
    pstrhttp_t *srv = server(c);

    switch (c->state) {
    case PSTRHTTP__CONN_HEAD:
        events = PF_POLL_IN;
        if (!pstrhttp__left(&c->in)) {
            /* Idle: keep little memory. */
            c->in.pos = c->in.length = 0;
            if (c->in.capacity > BUFFER_MIN)
                buffer_free(srv, &c->in);
            if (c->out.capacity > BUFFER_MIN)
                buffer_free(srv, &c->out);
            if (c->extra.capacity > BUFFER_MIN && !c->partial)
                buffer_free(srv, &c->extra);
        }
        if (pstrhttp__left(&c->in) || c->fresh || c->partial) {
            if (c->timer != PSTRHTTP__T_HEAD) /* For the whole head */
                timer_restart(c, PSTRHTTP__T_HEAD);
        } else if (c->timer != PSTRHTTP__T_IDLE) {
            timer_restart(c, PSTRHTTP__T_IDLE);
        }
        break;

    case PSTRHTTP__CONN_BODY:
    case PSTRHTTP__CONN_DRAIN:
        events = PF_POLL_IN;
        timer_restart(c, PSTRHTTP__T_BODY);
        break;

    case PSTRHTTP__CONN_LINGER:
        events = PF_POLL_IN;
        c->in.pos = c->in.length = 0;
        if (c->timer != PSTRHTTP__T_LINGER)
            timer_restart(c, PSTRHTTP__T_LINGER);
        break;

    case PSTRHTTP__CONN_REPLY:
    case PSTRHTTP__CONN_WRITE:
    case PSTRHTTP__CONN_UPGRADE:
        events = PF_POLL_OUT;
        if (c->timer != PSTRHTTP__T_WRITE || c->progress)
            timer_restart(c, PSTRHTTP__T_WRITE);
        c->progress = false;
        break;

    case PSTRHTTP__CONN_PARKED:
    case PSTRHTTP__CONN_SLEEP:
        if (!c->eof && wire(c)->aborted && wire(c)->aborted(c)) {
            if (detach(c))
                return;
            c->eof = true;
        }
        pstrhttp__conn_timer_off(c);
        if (!c->eof && pstrhttp__left(&c->in) < PARKED_MAX)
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
static void advance(struct pstrhttp__conn *c) {
    bool more = true;

    c->budget = WRITE_BUDGET;
    while (more) {
        switch (c->state) {
        case PSTRHTTP__CONN_HEAD:
            more = step_head(c);
            break;
        case PSTRHTTP__CONN_BODY:
            more = step_body(c);
            break;
        case PSTRHTTP__CONN_REPLY:
            more = step_reply(c);
            break;
        case PSTRHTTP__CONN_WRITE:
            more = step_write(c);
            break;
        case PSTRHTTP__CONN_DRAIN:
            more = step_drain(c);
            break;
        case PSTRHTTP__CONN_UPGRADE:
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
static void lost(struct pstrhttp__conn *c, bool gone) {
    if (c->state != PSTRHTTP__CONN_PARKED && c->state != PSTRHTTP__CONN_SLEEP) {
        pstrhttp__conn_close(c);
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

static void on_input(struct pstrhttp__conn *c) {
    size_t room = BUFFER_MIN / 2;
    pf_ssize_t n;

    if (c->state == PSTRHTTP__CONN_BODY
        && (c->unsized || c->bodyLeft > BUFFER_MIN))
        room = BODY_CHUNK;
    if (!pstrhttp__reserve(server(c), &c->in, room)) {
        if (c->state == PSTRHTTP__CONN_PARKED
            || c->state == PSTRHTTP__CONN_SLEEP)
            lost(c, true);
        else
            pstrhttp__conn_close(c);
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

    if (c->state == PSTRHTTP__CONN_PARKED || c->state == PSTRHTTP__CONN_SLEEP)
        arm(c);
    else
        advance(c);
}

static void on_event(struct pstrhttp__conn *c, unsigned events) {
    if (c->events & PF_POLL_IN) {
        if (events & (PF_POLL_IN | PF_POLL_HUP | PF_POLL_ERR))
            on_input(c);
    } else if (
        c->state == PSTRHTTP__CONN_PARKED || c->state == PSTRHTTP__CONN_SLEEP
    ) {
        if (events & (PF_POLL_HUP | PF_POLL_ERR))
            lost(c, true);
    } else {
        advance(c); /* Writes, or finds out that it can't */
    }
}

/* Starts serving a new connection on its loop. */
static void adopt(struct pstrhttp__conn *c) {
    struct pstrhttp__loop *l = c->loop;

    listpush(conns(l), c);
    c->state = PSTRHTTP__CONN_HEAD;
    c->pollId = pf_poller_add_socket(&l->poller, c->sock, PF_POLL_IN, c);
    if (c->pollId <= 0) {
        pstrhttp__conn_close(c);
        return;
    }
    c->events = PF_POLL_IN;
    if (l->closing)
        pstrhttp__conn_close(c);
    else
        arm(c);
}

/* Takes the mail: what other threads did to connections of this loop. */
static void on_mail(struct pstrhttp__conn *c) {
    switch (c->state) {
    case PSTRHTTP__CONN_NEW:
        adopt(c);
        break;
    case PSTRHTTP__CONN_PARKED:
        pstrhttp__conn_run(c);
        advance(c);
        break;
    case PSTRHTTP__CONN_SLEEP:
        c->state = PSTRHTTP__CONN_WRITE;
        advance(c);
        break;
    case PSTRHTTP__CONN_WS:
        pstrhttp__conn_close(c);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------ */
/* Accepting (loop 0)                                                       */
/* ------------------------------------------------------------------------ */

static void listen_set(struct pstrhttp__loops *h, bool on) {
    if (h->accepting != on) {
        h->accepting = on;
        pf_poller_modify(&h->loops[0].poller, h->listenId, on ? PF_POLL_IN : 0);
    }
}

/* True if there is room for one more connection. If not, whoever closes
   one wakes loop 0. */
static bool have_room(struct pstrhttp__loops *h) {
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
    struct pstrhttp__loops *h, pf_socket_t sock, const pf_sockaddr_t *peer
) {
    struct pstrhttp__conn *c = NULL;

    if (!h->wire->admit || h->wire->admit(h->srv, peer))
        c = pstrhttp__alloc(h->srv, sizeof(*c)); /* Zeroed */
    if (!c) {
        pf_socket_close(sock);
        return;
    }
    if (h->wire->direct)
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
    c->timer = PSTRHTTP__T_NONE;
    c->loop = &h->loops[h->next];
    h->wire->init(c);
    h->next = (h->next + 1) % h->loopCount;
    c->state = PSTRHTTP__CONN_NEW;
    if (c->loop == &h->loops[0])
        adopt(c);
    else
        post(c);
}

static void accept_all(struct pstrhttp__loops *h) {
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
                "%s: can't accept connections: %s",
                h->srv->backend->name,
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
static void accept_resume(struct pstrhttp__loops *h) {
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

static void expire(struct pstrhttp__conn *c) {
    switch (c->timer) {
    case PSTRHTTP__T_HEAD:
        pstrhttp__conn_timer_off(c);
        if (pstrhttp__left(&c->in) || c->partial) {
            pstrhttp__conn_refuse(c, 408);
            advance(c);
        } else {
            pstrhttp__conn_close(c);
        }
        break;
    case PSTRHTTP__T_BODY:
        pstrhttp__conn_timer_off(c);
        if (c->state == PSTRHTTP__CONN_BODY) {
            abort_exchange(c);
            pstrhttp__conn_refuse(c, 408);
            advance(c);
        } else {
            pstrhttp__conn_close(c);
        }
        break;
    default:
        pstrhttp__conn_close(c);
        break;
    }
}

/* Expires timers. Returns the time left to the next one, -1 for none. */
static int64_t run_timers(struct pstrhttp__loop *l) {
    uint64_t now = pf_time_ns(), next = UINT64_MAX;

    for (int t = 0; t < PSTRHTTP__T_COUNT; t++) {
        struct pstrhttp__conn *c;

        while ((c = listfirst(timers(l, t))) && c->deadline <= now)
            expire(c);
    }
    for (int t = 0; t < PSTRHTTP__T_COUNT; t++) {
        struct pstrhttp__conn *c = listfirst(timers(l, t));

        if (c && c->deadline < next)
            next = c->deadline;
    }
    if (next == UINT64_MAX)
        return -1;
    return next > now ? (int64_t)(next - now) : 0;
}

static void begin_shutdown(struct pstrhttp__loop *l) {
    struct pstrhttp__loops *h = l->h;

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
        if (c->state == PSTRHTTP__CONN_HEAD || c->state == PSTRHTTP__CONN_DRAIN)
            pstrhttp__conn_close(c);
    }
}

/* Past the stop timeout, closes everything that can be. Repeated until
   nothing is left: a running step may still suspend. */
static void force_shutdown(struct pstrhttp__loop *l) {
    pstrhttp_t *srv = l->h->srv;
    unsigned timeout = pstrhttp__stop_timeout(srv);

    if (listisempty(conns(l)) || timeout == PSTRHTTP__NO_STOP
        || pf_time_ns() - l->closingSince < (uint64_t)timeout * 1000000)
        return;

    pstrhttp__ws_abort(srv);
    LISTFOREACH_SAFE(conns(l), c) {
        if (c->state == PSTRHTTP__CONN_PARKED
            || c->state == PSTRHTTP__CONN_SLEEP)
            detach(c);
        else if (c->state != PSTRHTTP__CONN_WS)
            pstrhttp__conn_close(c);
    }
}

static void loop_serve(struct pstrhttp__loop *l) {
    struct pstrhttp__loops *h = l->h;
    bool acceptor = l == h->loops;
    pf_poll_event_t ev[EVENTS_MAX];
    int64_t timeout = -1;

    for (;;) {
        bool last;
        struct pstrhttp__conn *c;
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

void pstrhttp__loops_destroy(pstrhttp_t *srv) {
    struct pstrhttp__loops *h = srv->backendData;

    if (!h)
        return;

    for (size_t i = 0; h->loops && i < h->loopCount; i++) {
        struct pstrhttp__loop *l = &h->loops[i];

        /* A thread whose mail was read already may still be leaving. */
        while (PF_ATOMIC_LOAD(&l->senders))
            pf_thrd_yield();
        if (l->hasPoller)
            pf_poller_free(&l->poller);
        pstrhttp__free(srv, l->scratch, h->wire->scratchSize);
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

int pstrhttp__loops_create(
    pstrhttp_t *srv,
    const struct pstrhttp__wire *w,
    pf_socket_t sock,
    bool owned,
    int port,
    void *data
) {
    const struct pstrhttp_limits *lim = &srv->opt.limits;
    struct pstrhttp__loops *h;
    int rc;

    h = pstrhttp__alloc(srv, sizeof(*h));
    if (!h || pf_mtx_init(&h->addressLock, pf_mtx_plain) != pf_thrd_success) {
        pstrhttp__free(srv, h, sizeof(*h));
        if (owned)
            pf_socket_close(sock);
        return ENOMEM;
    }
    h->srv = srv;
    h->wire = w;
    h->data = data;
    h->listen = sock;
    h->ownsListen = owned;
    h->port = port;
    srv->backendData = h;

    h->durations[PSTRHTTP__T_HEAD] = duration(
        lim->headerTimeoutMs, DEFAULT_HEADER_MS
    );
    h->durations[PSTRHTTP__T_BODY] = duration(
        lim->bodyTimeoutMs, DEFAULT_BODY_MS
    );
    h->durations[PSTRHTTP__T_IDLE] = duration(
        lim->idleTimeoutMs, DEFAULT_IDLE_MS
    );
    h->durations[PSTRHTTP__T_WRITE] = duration(WRITE_MS, 0);
    h->durations[PSTRHTTP__T_LINGER] = duration(LINGER_MS, 0);
    PF_ATOMIC_STORE(&h->stop, 0);
    PF_ATOMIC_STORE(&h->acceptorDone, 0);
    PF_ATOMIC_STORE(&h->count, 0);
    PF_ATOMIC_STORE(&h->full, 0);

    rc = ENOMEM;
    if (lim->maxPerAddress && w->direct) {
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
        struct pstrhttp__loop *l = &h->loops[i];

        l->h = h;
        l->srv = srv;
        l->wire = w;
        l->maxHeaders = lim->maxHeaders ? lim->maxHeaders : DEFAULT_MAX_HEADERS;
        mpscinit(struct pstrhttp__conn, mail, &l->mail);
        PF_ATOMIC_STORE(&l->senders, 0);
        listinit(struct pstrhttp__conn, link, &l->conns);
        listinit(struct pstrhttp__conn, link, &l->graveyard);
        for (int t = 0; t < PSTRHTTP__T_COUNT; t++)
            listinit(struct pstrhttp__conn, timerLink, &l->timers[t]);
        rc = ENOMEM;
        l->scratch = pstrhttp__alloc(srv, w->scratchSize);
        if (!l->scratch)
            goto fail;
        rc = pf_errno(pf_poller_init(&l->poller, srv->allocator));
        if (rc)
            goto fail;
        l->hasPoller = true;
    }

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
    pstrhttp__loops_destroy(srv);
    return rc;
}

static void join_from(struct pstrhttp__loops *h, size_t first) {
    for (size_t i = first; i < h->loopCount; i++) {
        if (h->loops[i].hasThread) {
            pf_thrd_join(h->loops[i].thread, NULL);
            h->loops[i].hasThread = false;
        }
    }
}

/* Starts the threads of the loops from `first` on. */
static int spawn_from(struct pstrhttp__loops *h, size_t first) {
    /* Loop 0 last: it must not serve if another one fails. */
    for (size_t i = h->loopCount; i-- > first;) {
        struct pstrhttp__loop *l = &h->loops[i];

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

int pstrhttp__loops_run(pstrhttp_t *srv) {
    struct pstrhttp__loops *h = srv->backendData;
    int rc = spawn_from(h, 1);

    if (rc)
        return rc;
    loop_serve(&h->loops[0]);
    join_from(h, 1);
    return 0;
}

int pstrhttp__loops_start(pstrhttp_t *srv) {
    return spawn_from(srv->backendData, 0);
}

void pstrhttp__loops_stop(pstrhttp_t *srv) {
    struct pstrhttp__loops *h = srv->backendData;
    int saved = errno;

    /* Async-signal-safe: a lock-free atomic and one write. Loop 0 tells
       the others; while stopping, every loop polls the timeout. */
    PF_ATOMIC_STORE(&h->stop, 1);
    pf_poller_wake(&h->loops[0].poller);
    errno = saved;
}

void pstrhttp__loops_join(pstrhttp_t *srv) { join_from(srv->backendData, 0); }

int pstrhttp__loops_port(const pstrhttp_t *srv) {
    const struct pstrhttp__loops *h = srv->backendData;
    return h ? h->port : 0;
}

void *pstrhttp__loops_data(const pstrhttp_t *srv) {
    const struct pstrhttp__loops *h = srv->backendData;
    return h ? h->data : NULL;
}
