/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Private backend interface.

    A backend moves bytes; the core owns routing, the pipeline and every
    HTTP decision it can make without the wire. Calls go both ways:

    core -> backend: the vtable below.
    backend -> core: the `pstrhttp__exchange_*` functions at the end.

    Unless stated otherwise, vtable functions return `0` or a positive errno
    code, and are called on the thread that owns the server or context.
*/

#ifndef PSTRHTTP_BACKEND_H
#define PSTRHTTP_BACKEND_H

#include "internal.h"

/** Features a backend supports. `pstrhttp_open` fails with ENOTSUP when
    the tree or options need one that is missing. */
enum pstrhttp__caps {
    PSTRHTTP__CAP_TLS = 1u << 0,
    PSTRHTTP__CAP_WS = 1u << 1,      /** WebSocket upgrades */
    PSTRHTTP__CAP_SUSPEND = 1u << 2, /** Parking a connection */
    PSTRHTTP__CAP_FD = 1u << 3,      /** Responses from a file descriptor */
    PSTRHTTP__CAP_STREAM = 1u << 4,  /** Streamed responses */
    PSTRHTTP__CAP_SOCKET = 1u << 5,  /** A listening socket from the user */
};

struct pstrhttp__backend {
    const char *name;
    enum pstrhttp_backend id;
    unsigned caps; /** `pstrhttp__caps` */

    /** Creates the backend state in `srv->backendData` and binds the
        listening socket. Called after the tree is compiled. */
    int (*create)(pstrhttp_t *srv);

    /** Frees the backend state. Called once, after the server stopped
        (or instead of running it when `pstrhttp_open` fails late). */
    void (*destroy)(pstrhttp_t *srv);

    /** Serves on the calling thread until `stop`. */
    int (*run)(pstrhttp_t *srv);

    /** Serves on background threads and returns. */
    int (*start)(pstrhttp_t *srv);

    /** Asks the server to stop. Must be async-signal-safe and callable
        from any thread: set a flag and wake the loop, nothing more. */
    void (*stop)(pstrhttp_t *srv);

    /** Waits until background threads from `start` have exited. */
    void (*join)(pstrhttp_t *srv);

    /** Returns the bound port. */
    int (*port)(const pstrhttp_t *srv);

    /** Sends the response of `ctx`: status, headers and the body kind the
        context holds (buffer, file descriptor or stream). The backend calls
        `pstrhttp__exchange_done` once the response is written. */
    int (*send)(pstrhttp_ctx_t *ctx);

    /** Parks the connection of a suspended context so the I/O thread can
        serve others, and unparks it to continue the pipeline. */
    int (*park)(pstrhttp_ctx_t *ctx);
    void (*unpark)(pstrhttp_ctx_t *ctx);

    /** Tells the backend that a stream has queued data or ended. Callable
        from any thread. */
    void (*kick)(pstrhttp_ctx_t *ctx);

    /** Completes a WebSocket upgrade of `ctx`. */
    int (*upgrade)(pstrhttp_ctx_t *ctx);
};

/* Built-in backends. Only the ones in this build are defined. */
extern const struct pstrhttp__backend pstrhttp__backend_dispatch;
extern const struct pstrhttp__backend pstrhttp__backend_microhttpd;
extern const struct pstrhttp__backend pstrhttp__backend_lws;
extern const struct pstrhttp__backend pstrhttp__backend_fastcgi;
extern const struct pstrhttp__backend pstrhttp__backend_http1;

/* Placeholders for backends that aren't implemented yet: `create` fails
   with ENOSYS and the rest do nothing. Remove once every backend is real. */
int pstrhttp__stub_create(pstrhttp_t *srv);
void pstrhttp__stub_server(pstrhttp_t *srv);
int pstrhttp__stub_run(pstrhttp_t *srv);
int pstrhttp__stub_port(const pstrhttp_t *srv);
int pstrhttp__stub_ctx(pstrhttp_ctx_t *ctx);
void pstrhttp__stub_ctx_void(pstrhttp_ctx_t *ctx);

#define PSTRHTTP__BACKEND_STUB(m_name, m_id) \
    {                                        \
        .name = m_name,                      \
        .id = m_id,                          \
        .caps = 0,                           \
        .create = pstrhttp__stub_create,     \
        .destroy = pstrhttp__stub_server,    \
        .run = pstrhttp__stub_run,           \
        .start = pstrhttp__stub_run,         \
        .stop = pstrhttp__stub_server,       \
        .join = pstrhttp__stub_server,       \
        .port = pstrhttp__stub_port,         \
        .send = pstrhttp__stub_ctx,          \
        .park = pstrhttp__stub_ctx,          \
        .unpark = pstrhttp__stub_ctx_void,   \
        .kick = pstrhttp__stub_ctx_void,     \
        .upgrade = pstrhttp__stub_ctx,       \
    }

/** Returns the backend for `id`, resolving AUTO, or NULL if not built. */
const struct pstrhttp__backend *pstrhttp__backend_find(
    enum pstrhttp_backend id
);

/* Backend -> core. */

/** Starts an exchange: the request line and headers are complete.
    Returns a context owned by the calling thread, or NULL with errno set
    (the backend then answers 500 or 503 itself). */
pstrhttp_ctx_t *pstrhttp__exchange_begin(
    pstrhttp_t *srv, void *conn, const struct pstrhttp__request *req
);

/** Passes a chunk of the request body; `length == 0` ends it. */
int pstrhttp__exchange_body(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
);

/** The client disconnected before the response was sent. */
void pstrhttp__exchange_aborted(pstrhttp_ctx_t *ctx);

/** The response was written (or failed); `ctx` returns to the pool. */
void pstrhttp__exchange_done(pstrhttp_ctx_t *ctx);

#endif /* PSTRHTTP_BACKEND_H */
