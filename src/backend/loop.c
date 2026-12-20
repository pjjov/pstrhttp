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

    Files: conn.c is the state machine, accept.c takes new connections
    in, and this one runs the loops and their threads.
*/

#include "backend/loop.h"
#include "backend/backend.h"
#include "backend/loop_private.h"
#include "core/server.h"
#include "ws/ws.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <string.h>

/** Time without any progress writing a response, and time to drop input
    before closing. */
#define WRITE_MS 60000
#define LINGER_MS 2000

/** Longest wait of shutdown between two looks at the stop timeout: a
    later `pstrhttp_stop` may have shortened it. */
#define SHUTDOWN_TICK_NS (PSTRHTTP__SHUTDOWN_TICK_MS * (uint64_t)1000000)

#define EVENTS_MAX 64

/* ------------------------------------------------------------------------ */
/* Loop                                                                     */
/* ------------------------------------------------------------------------ */

/* Expires timers. Returns the time left to the next one, -1 for none. */
static int64_t run_timers(struct pstrhttp__loop *l) {
    uint64_t now = pf_time_ns(), next = UINT64_MAX;

    for (int t = 0; t < PSTRHTTP__T_COUNT; t++) {
        struct pstrhttp__conn *c;

        while ((c = listfirst(timers(l, t))) && c->deadline <= now)
            pstrhttp__conn_expire(c);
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
            pstrhttp__conn_detach(c);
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
                pstrhttp__accept_all(h);
            else if (c->pollId == ev[i].id)
                pstrhttp__conn_event(c, ev[i].events);
        }

        /* Read before the mail: new connections sent before it was set
           are in the mailbox by now. */
        last = PF_ATOMIC_LOAD(&h->acceptorDone);
        while ((c = mpsctryrecv(mail(l))))
            pstrhttp__conn_mail(c);

        if (acceptor && PF_ATOMIC_LOAD(&h->stop))
            last = true;
        if (last && !l->closing)
            begin_shutdown(l);
        if (l->closing)
            force_shutdown(l);
        else if (acceptor)
            pstrhttp__accept_resume(h);

        timeout = run_timers(l);
        if (l->closing && (timeout < 0 || timeout > (int64_t)SHUTDOWN_TICK_NS))
            timeout = (int64_t)SHUTDOWN_TICK_NS;
        if (acceptor && h->pauseUntil
            && (timeout < 0 || timeout > (int64_t)PSTRHTTP__ACCEPT_PAUSE_NS))
            timeout = (int64_t)PSTRHTTP__ACCEPT_PAUSE_NS;

        /* Freed only now: events of this batch can't see them. */
        while ((c = listshift(graveyard(l))))
            pstrhttp__free(h->srv, c, conn_size(h->wire));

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

static void set_durations(struct pstrhttp__loops *h) {
    const struct pstrhttp_limits *lim = &h->srv->opt.limits;

    h->durations[PSTRHTTP__T_HEAD] = duration(
        lim->headerTimeoutMs, PSTRHTTP__DEFAULT_HEADER_MS
    );
    h->durations[PSTRHTTP__T_BODY] = duration(
        lim->bodyTimeoutMs, PSTRHTTP__DEFAULT_BODY_MS
    );
    h->durations[PSTRHTTP__T_IDLE] = duration(
        lim->idleTimeoutMs, PSTRHTTP__DEFAULT_IDLE_MS
    );
    h->durations[PSTRHTTP__T_WRITE] = duration(WRITE_MS, 0);
    h->durations[PSTRHTTP__T_LINGER] = duration(LINGER_MS, 0);
}

static int loop_init(struct pstrhttp__loops *h, struct pstrhttp__loop *l) {
    size_t maxHeaders = h->srv->opt.limits.maxHeaders;
    int rc;

    l->h = h;
    l->srv = h->srv;
    l->wire = h->wire;
    l->maxHeaders = maxHeaders ? maxHeaders : PSTRHTTP__DEFAULT_MAX_HEADERS;
    mpscinit(struct pstrhttp__conn, mail, &l->mail);
    PF_ATOMIC_STORE(&l->senders, 0);
    listinit(struct pstrhttp__conn, link, &l->conns);
    listinit(struct pstrhttp__conn, link, &l->graveyard);
    for (int t = 0; t < PSTRHTTP__T_COUNT; t++)
        listinit(struct pstrhttp__conn, timerLink, &l->timers[t]);

    l->scratch = pstrhttp__alloc(h->srv, h->wire->scratchSize);
    if (!l->scratch)
        return ENOMEM;
    rc = pstrhttp__errno(pf_poller_init(&l->poller, h->srv->allocator));
    l->hasPoller = !rc;
    return rc;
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

    set_durations(h);
    PF_ATOMIC_STORE(&h->stop, 0);
    PF_ATOMIC_STORE(&h->acceptorDone, 0);
    PF_ATOMIC_STORE(&h->count, 0);
    PF_ATOMIC_STORE(&h->full, 0);

    rc = ENOMEM;
    if (lim->maxPerAddress && w->direct && pstrhttp__addresses_init(h))
        goto fail;

    h->loopCount = srv->opt.ioThreads ? srv->opt.ioThreads : 1;
    h->loops = pstrhttp__alloc(srv, h->loopCount * sizeof(*h->loops));
    if (!h->loops)
        goto fail;
    for (size_t i = 0; i < h->loopCount; i++) {
        rc = loop_init(h, &h->loops[i]);
        if (rc)
            goto fail;
    }

    rc = pstrhttp__errno(pf_socket_set_nonblocking(h->listen, true));
    if (rc)
        goto fail;
    rc = pf_poller_add_socket(&h->loops[0].poller, h->listen, PF_POLL_IN, NULL);
    if (rc < 0) {
        rc = pstrhttp__errno(rc);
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
