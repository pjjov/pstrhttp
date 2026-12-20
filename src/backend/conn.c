/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Connections of the event loop: a state machine, described in loop.c.
*/

#include "backend/backend.h"
#include "backend/loop.h"
#include "backend/loop_private.h"
#include "core/ctx.h"
#include "core/server.h"
#include "http/response.h"
#include "http/stream.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/io.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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

void pstrhttp__conn_post(struct pstrhttp__conn *c) {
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

    pstrhttp__address_leave(h, c->address);
    PF_ATOMIC_FETCH_SUB(&h->count, 1);
    if (PF_ATOMIC_LOAD(&h->full))
        pf_poller_wake(&h->loops[0].poller);
}

bool pstrhttp__conn_detach(struct pstrhttp__conn *c) {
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

    if (ctx->streaming || !pstrhttp__status_has_body(ctx->status))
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
    return !c->expect && (c->unsized || c->bodyLeft <= PSTRHTTP__DISCARD_MAX);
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
void pstrhttp__loops_post(pstrhttp_ctx_t *ctx) {
    pstrhttp__conn_post(ctx->conn);
}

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
        if (c->discarded > PSTRHTTP__DISCARD_MAX)
            break;
    }
    if (c->bodyDone)
        c->state = PSTRHTTP__CONN_HEAD;
    else
        linger(c);
    return true;
}

static void ws_release(void *data) { pstrhttp__conn_post(data); }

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

/* Waits for a request head, or for the rest of one. */
static void arm_head(struct pstrhttp__conn *c) {
    pstrhttp_t *srv = server(c);
    bool idle = !pstrhttp__left(&c->in);

    if (idle) {
        /* Keep little memory. */
        c->in.pos = c->in.length = 0;
        if (c->in.capacity > BUFFER_MIN)
            buffer_free(srv, &c->in);
        if (c->out.capacity > BUFFER_MIN)
            buffer_free(srv, &c->out);
        if (c->extra.capacity > BUFFER_MIN && !c->partial)
            buffer_free(srv, &c->extra);
    }
    if (!idle || c->fresh || c->partial) {
        if (c->timer != PSTRHTTP__T_HEAD) /* For the whole head */
            timer_restart(c, PSTRHTTP__T_HEAD);
    } else if (c->timer != PSTRHTTP__T_IDLE) {
        timer_restart(c, PSTRHTTP__T_IDLE);
    }
}

/* Registers for what the state waits for, and sets its timer. */
static void arm(struct pstrhttp__conn *c) {
    unsigned events = 0;

    switch (c->state) {
    case PSTRHTTP__CONN_HEAD:
        events = PF_POLL_IN;
        arm_head(c);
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
            if (pstrhttp__conn_detach(c))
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
    if (pstrhttp__conn_detach(c))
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

void pstrhttp__conn_event(struct pstrhttp__conn *c, unsigned events) {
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

void pstrhttp__conn_adopt(struct pstrhttp__conn *c) {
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

void pstrhttp__conn_mail(struct pstrhttp__conn *c) {
    switch (c->state) {
    case PSTRHTTP__CONN_NEW:
        pstrhttp__conn_adopt(c);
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

void pstrhttp__conn_expire(struct pstrhttp__conn *c) {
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
