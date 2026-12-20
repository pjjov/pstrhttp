/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Streamed responses.

    Producer (any thread, one at a time): `pstrhttp_stream_write` copies
    the data into a chunk and sends it on a bounded `spsc`; `queued`
    counts the bytes, so a full queue is EAGAIN. Consumer (the backend,
    on the thread sending the response): `pstrhttp__stream_pull`.

    Waking the consumer: when the queue is empty the backend parks its
    connection, then calls `pstrhttp__stream_sleep`: AWAKE -> SLEEPING,
    and a second look at the queue. Parking comes first, since waking a
    connection that isn't parked is undefined for some backends. Whoever moves SLEEPING -> AWAKE (a
    writer, `stream_end`, or the consumer itself on that second look)
    wakes the connection, exactly once: a writer through `backend->kick`.
    While SLEEPING the connection is parked and can't go away, so `kick`
    is safe; once the backend is done the state is GONE and no one wakes
    anything.

    Back-pressure: a writer that gets EAGAIN sets `wantNotify` and looks
    again, so a consumer that drained in between can't be missed; after
    taking chunks the consumer clears it and calls the notify callback.

    Lifetime: two references, the user's (until `pstrhttp_stream_end`)
    and the exchange's (until the backend's `exchange_done`). The context
    returns to the pool with the last one. Until then it counts as an
    orphan (see exchange.c), so `pstrhttp_close` waits for
    `pstrhttp_stream_end`.
*/

#include "http/stream.h"
#include "backend/backend.h"
#include "core/ctx.h"
#include "core/server.h"
#include "http/response.h"

#include <errno.h>
#include <iter/spsc.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <string.h>

/** Chunks and bytes a stream queues before writes get EAGAIN. A write
    into an empty queue is always taken, whatever its size. */
#define CHUNKS_MAX 64
#define BYTES_MAX ((size_t)1 << 20)

enum { AWAKE, SLEEPING, GONE };

struct chunk {
    char *data;
    size_t length;
};

struct pstrhttp_stream_t {
    pstrhttp_ctx_t *ctx;
    spsc(struct chunk) queue;
    PF_ATOMIC(size_t) queued; /** Bytes in `queue` and `current` */
    PF_ATOMIC(int) ended;     /** `pstrhttp_stream_end` was called */
    PF_ATOMIC(int) closed;    /** No more data is wanted: EPIPE */
    PF_ATOMIC(int) state;
    PF_ATOMIC(int) wantNotify;
    PF_ATOMIC(int) refs;

    /* Notify callback, set from any thread. */
    pf_mtx_t lock;
    void (*notify)(pstrhttp_stream_t *, void *);
    void *notifyUser;

    /* Consumer side. */
    struct chunk current;
    size_t offset; /** Bytes of `current` already sent */
};

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static void call_notify(pstrhttp_stream_t *s) {
    void (*fn)(pstrhttp_stream_t *, void *);
    void *user;

    pf_mtx_lock(&s->lock);
    fn = s->notify;
    user = s->notifyUser;
    pf_mtx_unlock(&s->lock);

    if (fn)
        fn(s, user);
}

static void free_chunk(pstrhttp_t *srv, struct chunk *c) {
    pstrhttp__free(srv, c->data, c->length);
    c->data = NULL;
    c->length = 0;
}

/* Drops one reference; the last one frees the queue and the context. */
static void release(pstrhttp_stream_t *s) {
    pstrhttp_ctx_t *ctx = s->ctx;
    pstrhttp_t *srv = ctx->srv;
    struct chunk c;

    if (PF_ATOMIC_FETCH_SUB(&s->refs, 1) != 1)
        return;

    /* Both sides are done: the consumer's calls are safe here. */
    free_chunk(srv, &s->current);
    while (spsctryrecv(s->queue, &c) == ITER_OK)
        free_chunk(srv, &c);
    spscfree(s->queue);
    pf_mtx_destroy(&s->lock);

    ctx->stream = NULL;
    pstrhttp__orphan_done(ctx);
}

/* Wakes a sleeping consumer through the backend. */
static void wake(pstrhttp_stream_t *s) {
    int expected = SLEEPING;

    if (PF_ATOMIC_COMPARE_EXCHANGE_STRONG(&s->state, &expected, AWAKE))
        s->ctx->backend->kick(s->ctx);
}

/* ------------------------------------------------------------------------ */
/* Producer                                                                 */
/* ------------------------------------------------------------------------ */

PSTR_API pstrhttp_stream_t *pstrhttp_stream(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *s;

    if (!ctx || ctx->stage > PSTRHTTP__STAGE_AFTER) {
        errno = EINVAL;
        return NULL;
    }
    if (ctx->stream && ctx->streaming)
        return ctx->stream;
    if (ctx->stream) {
        errno = EBUSY; /* The first stream was replaced by an error */
        return NULL;
    }

    s = allocate(pstrhttp__ctx_arena(ctx), sizeof(*s));
    if (!s) {
        errno = ENOMEM;
        return NULL;
    }
    memset(s, 0, sizeof(*s));
    s->ctx = ctx;
    s->queue = spscnew(struct chunk, CHUNKS_MAX, ctx->srv->allocator);
    if (!s->queue) {
        errno = ENOMEM;
        return NULL;
    }
    if (pf_mtx_init(&s->lock, pf_mtx_plain) != pf_thrd_success) {
        spscfree(s->queue);
        errno = ENOMEM;
        return NULL;
    }
    PF_ATOMIC_STORE(&s->queued, 0);
    PF_ATOMIC_STORE(&s->ended, 0);
    PF_ATOMIC_STORE(&s->closed, 0);
    PF_ATOMIC_STORE(&s->state, AWAKE);
    PF_ATOMIC_STORE(&s->wantNotify, 0);
    PF_ATOMIC_STORE(&s->refs, 2);

    pstrhttp__body_reset(ctx);
    pstrhttp__orphan_add(ctx->srv);
    ctx->stream = s;
    ctx->streaming = true;
    return s;
}

/* Returns true if `length` more bytes fit. */
static bool room(pstrhttp_stream_t *s, size_t length) {
    size_t queued = PF_ATOMIC_LOAD(&s->queued);
    return queued == 0 || (length <= BYTES_MAX && queued <= BYTES_MAX - length);
}

/* Queues `length` bytes as one chunk. */
static int push(pstrhttp_stream_t *s, const char *data, size_t length) {
    pstrhttp_t *srv = s->ctx->srv;
    struct chunk c;

    if (PF_ATOMIC_LOAD(&s->closed) || PF_ATOMIC_LOAD(&s->state) == GONE)
        return EPIPE;
    if (PF_ATOMIC_LOAD(&s->ended))
        return EINVAL;
    if (length == 0)
        return 0;

    if (!room(s, length)) {
        /* Ask first, then look again: see the overview. */
        PF_ATOMIC_STORE(&s->wantNotify, 1);
        if (!room(s, length))
            return EAGAIN;
    }

    c.length = length;
    c.data = pstrhttp__alloc(srv, length);
    if (!c.data)
        return ENOMEM;
    memcpy(c.data, data, length);

    /* Counted before the send, so the consumer never subtracts first. */
    PF_ATOMIC_FETCH_ADD(&s->queued, length);
    if (spsctrysend(s->queue, &c) != ITER_OK) {
        /* Out of chunks: ask, then try once more, like above. */
        PF_ATOMIC_STORE(&s->wantNotify, 1);
        if (spsctrysend(s->queue, &c) != ITER_OK) {
            PF_ATOMIC_FETCH_SUB(&s->queued, length);
            free_chunk(srv, &c);
            return EAGAIN;
        }
    }

    wake(s);
    return 0;
}

PSTR_API int pstrhttp_stream_write(
    pstrhttp_stream_t *stream, const char *data, size_t length
) {
    if (!stream || (!data && length))
        return EINVAL;
    return push(stream, data, length);
}

/* Appends an SSE field, one `name: line` per line of `value`. CR, LF
   and CRLF all break lines. */
static int field(pstring_t *out, const char *name, const char *value) {
    const char *p = value;

    do {
        size_t n = strcspn(p, "\r\n");

        if (pstrfmt(out, "%s: %.*s\n", name, (int)n, p))
            return ENOMEM;
        p += n;
        if (*p == '\r' && p[1] == '\n')
            p += 2;
        else if (*p)
            p++;
        else
            break;
    } while (1);
    return 0;
}

PSTR_API int pstrhttp_stream_event(
    pstrhttp_stream_t *stream,
    const char *event,
    const char *id,
    const char *data
) {
    pstring_t text = { 0 };
    int rc;

    if (!stream || !data)
        return EINVAL;
    /* One-line fields; NUL can't appear in a C string. */
    if ((event && strpbrk(event, "\r\n")) || (id && strpbrk(id, "\r\n")))
        return EINVAL;

    rc = pstralloc(&text, strlen(data) + 64, stream->ctx->srv->allocator);
    if (!rc && event)
        rc = field(&text, "event", event);
    if (!rc && id)
        rc = field(&text, "id", id);
    if (!rc)
        rc = field(&text, "data", data);
    if (!rc)
        rc = pstrcats(&text, "\n", 0) ? ENOMEM : 0;
    if (!rc)
        rc = push(stream, pstrbuf(&text), pstrlen(&text));

    pstrfree(&text);
    return rc;
}

PSTR_API void pstrhttp_stream_notify(
    pstrhttp_stream_t *stream,
    void (*fn)(pstrhttp_stream_t *, void *),
    void *user
) {
    if (!stream)
        return;

    pf_mtx_lock(&stream->lock);
    stream->notify = fn;
    stream->notifyUser = user;
    pf_mtx_unlock(&stream->lock);
}

PSTR_API void pstrhttp_stream_end(pstrhttp_stream_t *stream) {
    if (!stream)
        return;

    PF_ATOMIC_STORE(&stream->ended, 1);
    wake(stream);
    release(stream);
}

/* ------------------------------------------------------------------------ */
/* Consumer                                                                 */
/* ------------------------------------------------------------------------ */

int pstrhttp__stream_pull(
    pstrhttp_stream_t *s, char *buf, size_t max, size_t *n
) {
    pstrhttp_t *srv = s->ctx->srv;
    /* Read first: every chunk sent before `ended` is visible after. */
    int ended = PF_ATOMIC_LOAD(&s->ended);
    size_t got = 0;

    *n = 0;
    if (PF_ATOMIC_LOAD(&s->closed))
        return PSTRHTTP__PULL_CLOSED;

    while (got < max) {
        size_t take;

        if (s->offset == s->current.length) {
            free_chunk(srv, &s->current);
            s->offset = 0;
            if (spsctryrecv(s->queue, &s->current) != ITER_OK)
                break;
        }

        take = s->current.length - s->offset;
        if (take > max - got)
            take = max - got;
        memcpy(buf + got, s->current.data + s->offset, take);
        s->offset += take;
        got += take;
    }

    *n = got;
    if (got) {
        PF_ATOMIC_FETCH_SUB(&s->queued, got);
        if (PF_ATOMIC_LOAD(&s->wantNotify)
            && PF_ATOMIC_EXCHANGE(&s->wantNotify, 0))
            call_notify(s);
        return PSTRHTTP__PULL_DATA;
    }
    if (ended && s->offset == s->current.length && !spsclen(s->queue))
        return PSTRHTTP__PULL_EOF;
    return PSTRHTTP__PULL_WAIT;
}

/* Something for the consumer: data, the end, or closing. */
static bool ready(pstrhttp_stream_t *s) {
    return PF_ATOMIC_LOAD(&s->queued) || PF_ATOMIC_LOAD(&s->ended)
        || PF_ATOMIC_LOAD(&s->closed);
}

bool pstrhttp__stream_sleep(pstrhttp_stream_t *s) {
    int expected = AWAKE;

    if (!PF_ATOMIC_COMPARE_EXCHANGE_STRONG(&s->state, &expected, SLEEPING))
        return false;
    if (!ready(s))
        return true; /* A writer will kick */

    /* Raced with a writer: whoever leaves SLEEPING wakes. */
    expected = SLEEPING;
    return !PF_ATOMIC_COMPARE_EXCHANGE_STRONG(&s->state, &expected, AWAKE);
}

bool pstrhttp__stream_close(pstrhttp_stream_t *s) {
    int expected = SLEEPING;

    PF_ATOMIC_STORE(&s->closed, 1);
    return PF_ATOMIC_COMPARE_EXCHANGE_STRONG(&s->state, &expected, AWAKE);
}

void pstrhttp__stream_done(pstrhttp_stream_t *s) {
    size_t n = 0;
    char none;

    PF_ATOMIC_STORE(&s->state, GONE);

    /* Cut short: the client went away, shutdown closed the stream, or
       an error response replaced it. */
    if (pstrhttp__stream_pull(s, &none, 0, &n) != PSTRHTTP__PULL_EOF) {
        PF_ATOMIC_STORE(&s->closed, 1);
        PF_ATOMIC_STORE(&s->ctx->aborted, 1);
        call_notify(s);
    }
    release(s);
}
