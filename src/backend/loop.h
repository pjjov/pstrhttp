/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Event loop shared by the backends that speak a protocol themselves.

    loop.c owns sockets, threads, timers, limits and shutdown, and moves a
    connection through the states of an exchange. A `pstrhttp__wire` turns
    bytes into requests and responses into bytes: backend/http1.c and
    backend/fastcgi.c have one each.
    Everything here runs on the loop thread of the connection.
*/

#ifndef PSTRHTTP_LOOP_H
#define PSTRHTTP_LOOP_H

#include "backend.h"

#include "fcgi.h"
#include "h1.h"

#include <cpolyfill/poller.h>
#include <iter/list.h>
#include <iter/mpsc.h>

/** Spare bytes in front of each piece of a framed body, for the wire. */
#define PSTRHTTP__FRAME_ROOM 8

enum pstrhttp__conn_state {
    PSTRHTTP__CONN_NEW, /** In the mailbox of its loop for the first time */
    PSTRHTTP__CONN_HEAD,
    PSTRHTTP__CONN_RUN, /** Inside `pstrhttp__conn_run` */
    PSTRHTTP__CONN_BODY,
    PSTRHTTP__CONN_REPLY,
    PSTRHTTP__CONN_PARKED,
    PSTRHTTP__CONN_WRITE,
    PSTRHTTP__CONN_SLEEP,
    PSTRHTTP__CONN_DRAIN,
    PSTRHTTP__CONN_UPGRADE,
    PSTRHTTP__CONN_WS,
    PSTRHTTP__CONN_LINGER,
    PSTRHTTP__CONN_FAILED, /** `send` failed: close */
    PSTRHTTP__CONN_CLOSED, /** In the graveyard */
};

enum pstrhttp__timer {
    PSTRHTTP__T_HEAD,
    PSTRHTTP__T_BODY,
    PSTRHTTP__T_IDLE,
    PSTRHTTP__T_WRITE,
    PSTRHTTP__T_LINGER,
    PSTRHTTP__T_COUNT,
    PSTRHTTP__T_NONE = PSTRHTTP__T_COUNT,
};

struct pstrhttp__buffer {
    char *data;
    size_t pos, length, capacity; /** Bytes `pos` to `length` are left */
};

struct pstrhttp__conn {
    struct pstrhttp__loop *loop;
    enum pstrhttp__conn_state state;
    enum pstrhttp__conn_state next; /** After REPLY */
    pf_socket_t sock;
    int pollId;       /** 0 if not registered */
    unsigned events;  /** Registered for */
    list_node_t link; /** In `loop->conns` or `loop->graveyard` */
    mpsc_node_t mail;

    list_node_t timerLink;
    enum pstrhttp__timer timer;
    uint64_t deadline;
    bool progress; /** Bytes were written since the timer was set */

    char address[48]; /** Zero-padded, "" if it doesn't count */

    /* Input. */
    struct pstrhttp__buffer in;
    bool fresh;   /** No request arrived yet */
    bool partial; /** Part of a request head was taken out of `in` */
    bool eof;     /** The peer won't send more, or gave up */

    /* Current request, set by `wire->head`. */
    pstrhttp_ctx_t *ctx; /** Until the response is written */
    bool keepAlive;
    bool expect;       /** The client waits for `100 Continue` */
    bool unsized;      /** The size of the body shows at its end */
    bool bodyDone;     /** The body was read to its end */
    uint64_t bodyLeft; /** Unless `unsized` */
    size_t discarded;

    /* Response: `out`, then whichever source is set. */
    struct pstrhttp__buffer out;
    const char *data; /** In the exchange */
    size_t dataLeft;
    int fd; /** Of the exchange, -1 if none */
    uint64_t fdOffset, fdLeft;
    pstrhttp_stream_t *stream;
    bool framed; /** The body goes through `wire->frame` and `finish` */
    size_t budget;

    /* State of the wire. `extra` is freed with the connection, and while
       it is idle. */
    struct pstrhttp__buffer extra;
    union {
        struct {
            struct pstrhttp__h1_scan scan;
            struct pstrhttp__h1_chunked decoder;
            int minor;
        } h1;
        struct {
            struct pstrhttp__fcgi_reader reader;
            unsigned id;
            bool open; /** From BEGIN_REQUEST to the END_REQUEST sent */
            bool keep; /** FCGI_KEEP_CONN */
            bool hasLength;
            uint64_t length; /** CONTENT_LENGTH, if `hasLength` */
            uint64_t received;
        } fcgi;
    } u;
};

struct pstrhttp__loop {
    struct pstrhttp__loops *h;
    pstrhttp_t *srv;
    const struct pstrhttp__wire *wire;
    void *scratch; /** `wire->scratchSize` bytes, zeroed once */
    size_t maxHeaders;
    bool closing;

    pf_poller_t poller;
    bool hasPoller;
    pf_thrd_t thread;
    bool hasThread;

    mpsc_t mail;
    /** Threads inside `post`: they wake the poller after the send, so the
        loop can't be freed before they leave. */
    PF_ATOMIC(int) senders;

    list_t conns;
    list_t graveyard; /** Closed, freed after the batch of events */
    list_t timers[PSTRHTTP__T_COUNT];
    uint64_t closingSince;
};

/** Results of `wire->body` besides 0 and a status to refuse with. */
enum {
    PSTRHTTP__WIRE_MORE = -1, /** Nothing until more input arrives */
    PSTRHTTP__WIRE_GONE = -2, /** The peer gave up or broke: close */
};

/** A protocol. Functions returning bool fail with false, for lack of
    memory unless stated otherwise; the connection is then closed. */
struct pstrhttp__wire {
    const struct pstrhttp__backend *backend;
    size_t scratchSize;

    /** Connections come from the clients, so `maxPerAddress` counts. */
    bool direct;

    /** Whether to keep a connection from `peer`; NULL: all. Loop 0. */
    bool (*admit)(pstrhttp_t *srv, const pf_sockaddr_t *peer);

    /** Sets up `c->u` (zeroed) for a new connection. */
    void (*init)(struct pstrhttp__conn *c);

    /** Looks for a request in `c->in`, which isn't empty, and starts it:
        sets the fields above, `c->ctx` and calls `pstrhttp__conn_run`, or
        `pstrhttp__conn_refuse`. Returns true if the next step can run,
        false to wait for more. Anything put in `c->out` is written. */
    bool (*head)(struct pstrhttp__conn *c);

    /** Takes the next piece of the body from `c->in`, which isn't empty,
        into a slice that may be empty, and sets `bodyDone` at the end.
        In the state DRAIN the request was answered already. */
    int (*body)(struct pstrhttp__conn *c, const char **data, size_t *length);

    /** Queues what `c->expect` waits for; NULL if that is never set. */
    bool (*interim)(struct pstrhttp__conn *c);

    /** Whether the input waiting in `c->in` takes the request back. Asked
        while it is parked or asleep; NULL if the protocol can't say. */
    bool (*aborted)(struct pstrhttp__conn *c);

    /** Queues the head of the response of `c->ctx`, and sets `keepAlive`
        (see `pstrhttp__conn_reusable`) and `framed`. */
    bool (*response)(struct pstrhttp__conn *c);

    /** Queues a whole plain error response, for a request without an
        exchange. False also if there is nobody to answer. */
    bool (*refusal)(struct pstrhttp__conn *c, int status);

    /* Framed bodies: `frame` wraps the last `n` bytes of `c->out`, behind
       `PSTRHTTP__FRAME_ROOM` spare ones. Unless the wire fills that room
       to the last byte, nothing may come before it, so it can move
       `c->out.pos`: true for streams, which start on an empty `out`.
       `finish` queues the end, also when there is no body. */
    bool (*frame)(struct pstrhttp__conn *c, size_t n);
    bool (*finish)(struct pstrhttp__conn *c);
};

/* For wires. */

static inline size_t pstrhttp__left(const struct pstrhttp__buffer *b) {
    return b->length - b->pos;
}

/** Makes room for `room` more bytes; may move what is there. */
bool pstrhttp__reserve(
    pstrhttp_t *srv, struct pstrhttp__buffer *b, size_t room
);

/** Queue output. False without memory. */
bool pstrhttp__conn_append(
    struct pstrhttp__conn *c, const char *data, size_t length
);
bool pstrhttp__conn_string(struct pstrhttp__conn *c, const char *s);
PF_PRINTF(2, 3)
bool pstrhttp__conn_printf(struct pstrhttp__conn *c, const char *format, ...);

/** Queues `name: value\r\n`. */
bool pstrhttp__conn_field(struct pstrhttp__conn *c, const pstrhttp__header *h);

/** Queues `Content-Length`, unless the response is streamed or its status
    has no body. */
bool pstrhttp__conn_length(struct pstrhttp__conn *c);

/** Whether the connection can serve another request after this response. */
bool pstrhttp__conn_reusable(const struct pstrhttp__conn *c);

void pstrhttp__conn_timer_off(struct pstrhttp__conn *c);

/** Closes the connection and aborts its exchange. It must not be parked
    or asleep, as then someone else may be about to post it. */
void pstrhttp__conn_close(struct pstrhttp__conn *c);

/** Answers a request that has no exchange (anymore), and closes. */
void pstrhttp__conn_refuse(struct pstrhttp__conn *c, int status);

/** Runs the exchange. Returns true: there is always a next step. */
bool pstrhttp__conn_run(struct pstrhttp__conn *c);

/* Backend functions. `create` takes over the listening socket (closing it
   if `owned`, also on failure); `data` is the backend's. */

int pstrhttp__loops_create(
    pstrhttp_t *srv,
    const struct pstrhttp__wire *wire,
    pf_socket_t listen,
    bool owned,
    int port,
    void *data
);
void *pstrhttp__loops_data(const pstrhttp_t *srv);
void pstrhttp__loops_destroy(pstrhttp_t *srv);
int pstrhttp__loops_run(pstrhttp_t *srv);
int pstrhttp__loops_start(pstrhttp_t *srv);
void pstrhttp__loops_stop(pstrhttp_t *srv);
void pstrhttp__loops_join(pstrhttp_t *srv);
int pstrhttp__loops_port(const pstrhttp_t *srv);
int pstrhttp__loops_send(pstrhttp_ctx_t *ctx);
int pstrhttp__loops_park(pstrhttp_ctx_t *ctx);
void pstrhttp__loops_post(pstrhttp_ctx_t *ctx);

#define PSTRHTTP__LOOP_BACKEND(m_destroy)                         \
    .destroy = m_destroy, .run = pstrhttp__loops_run,             \
    .start = pstrhttp__loops_start, .stop = pstrhttp__loops_stop, \
    .join = pstrhttp__loops_join, .port = pstrhttp__loops_port,   \
    .send = pstrhttp__loops_send, .park = pstrhttp__loops_park,   \
    .unpark = pstrhttp__loops_post, .kick = pstrhttp__loops_post

#endif /* PSTRHTTP_LOOP_H */
