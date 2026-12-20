/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  What the files of the event loop share; wires only need loop.h. */

#ifndef PSTRHTTP_LOOP_PRIVATE_H
#define PSTRHTTP_LOOP_PRIVATE_H

#include "backend/loop.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <iter/dict.h>
#include <iter/list.h>
#include <iter/mpsc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

static inline conn_list conns(struct pstrhttp__loop *l) {
    return (conn_list)&l->conns;
}
static inline conn_list graveyard(struct pstrhttp__loop *l) {
    return (conn_list)&l->graveyard;
}
static inline timer_list timers(
    struct pstrhttp__loop *l, enum pstrhttp__timer t
) {
    return (timer_list)&l->timers[t];
}
static inline mailbox mail(struct pstrhttp__loop *l) {
    return (mailbox)&l->mail;
}

static inline pstrhttp_t *server(const struct pstrhttp__conn *c) {
    return c->loop->srv;
}

static inline const struct pstrhttp__wire *wire(
    const struct pstrhttp__conn *c
) {
    return c->loop->wire;
}

/** Size of a connection and the state of its wire behind it. */
static inline size_t conn_size(const struct pstrhttp__wire *w) {
    return sizeof(struct pstrhttp__conn) + w->stateSize;
}

/* Connections (backend/conn.c), on the loop thread unless noted. */

/** Hands `c` to its loop, from any thread. */
void pstrhttp__conn_post(struct pstrhttp__conn *c);

/** Starts serving a new connection on its loop. */
void pstrhttp__conn_adopt(struct pstrhttp__conn *c);

/** Handles poller events. */
void pstrhttp__conn_event(struct pstrhttp__conn *c, unsigned events);

/** Takes the mail: what other threads did to a connection. */
void pstrhttp__conn_mail(struct pstrhttp__conn *c);

/** The timer of `c` ran out. */
void pstrhttp__conn_expire(struct pstrhttp__conn *c);

/** Closes a parked or sleeping connection, if nobody is waking it up yet.
    Otherwise it stays, aborted, until its mail arrives. */
bool pstrhttp__conn_detach(struct pstrhttp__conn *c);

/* Accepting (backend/accept.c), on loop 0. */

/** Pause in accepting when the system is out of descriptors or memory. */
#define PSTRHTTP__ACCEPT_PAUSE_NS (100 * (uint64_t)1000000)

/** Accepts what is waiting. */
void pstrhttp__accept_all(struct pstrhttp__loops *h);

/** Starts accepting again once the reason to pause is gone. */
void pstrhttp__accept_resume(struct pstrhttp__loops *h);

/** Prepares the limit per address. Returns 0 or ENOMEM. */
int pstrhttp__addresses_init(struct pstrhttp__loops *h);

/** Stops counting a connection of `address`. Any loop. */
void pstrhttp__address_leave(struct pstrhttp__loops *h, const char *text);

#endif /* PSTRHTTP_LOOP_PRIVATE_H */
