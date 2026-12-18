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

#include <cpolyfill/socket.h>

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

    /** Sends the response of `ctx`: `ctx->status`, `ctx->resHeaders` and
        the body: `ctx->resLength` bytes of `ctx->resFd` from
        `ctx->resOffset` when `resFd >= 0` (backends with
        `PSTRHTTP__CAP_FD` take the descriptor and set `resFd` to -1, or
        use it until `pstrhttp__exchange_done`, which closes it; for the
        others the core reads it into `resBody` first), else
        `ctx->resBody`. The backend adds the framing
        headers (`Content-Length` or chunked encoding) and leaves the body
        out when `pstrhttp__response_has_body` is false. Once the response
        is written, or failed, it calls `pstrhttp__exchange_done`. Called
        by the core on the thread running the pipeline. */
    int (*send)(pstrhttp_ctx_t *ctx);

    /** `park` is called inside `pstrhttp__exchange_run` when a step
        suspended, or before the core hands the context to a worker: the
        connection must stop being served until `unpark`. `unpark` is
        callable from any thread (a worker, or the one calling
        `pstrhttp_resume`), but only after `park` has returned; the
        backend hands the context back to the thread that owns the
        connection, which calls `pstrhttp__exchange_run`. A parked
        connection is unparked exactly once, unless shutdown cancels it
        with `pstrhttp__exchange_cancel`. */
    int (*park)(pstrhttp_ctx_t *ctx);
    void (*unpark)(pstrhttp_ctx_t *ctx);

    /** Tells the backend that a stream has queued data or ended. Callable
        from any thread. */
    void (*kick)(pstrhttp_ctx_t *ctx);

    /** Sends the 101 response of `ctx` (`ctx->status`, `resHeaders`, no
        body), like `send`, for a WebSocket upgrade. Once it is written
        the backend hands the connection over with `pstrhttp__ws_attach`;
        if it fails, it calls `pstrhttp__exchange_done`. Only called on
        backends with `PSTRHTTP__CAP_WS`. */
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

/* Socket helpers for backends (backend/net.c). */

/** Binds the listening socket from the server options, or takes the
    user's (`*owned` is false: don't close it), and finds its port. On
    failure `*sock` is only set if `*owned`. Returns 0 or an errno code. */
int pstrhttp__listen(
    pstrhttp_t *srv, pf_socket_t *sock, bool *owned, int *port
);

/** Writes an IP address without its port, IPv4-mapped IPv6 addresses
    (dual stack) as plain IPv4; "" for other families and NULL. */
void pstrhttp__address_text(const struct sockaddr *sa, char *out, size_t size);

/* Backend -> core.

   An exchange goes:

       ctx = pstrhttp__exchange_begin(srv, backend, conn, &req);
       if (pstrhttp__exchange_run(ctx) == PSTRHTTP__RUN_BODY) {
           while (data arrives)
               if (pstrhttp__exchange_body(ctx, data, length)) break;
           pstrhttp__exchange_body(ctx, NULL, 0);   (unless it broke)
           pstrhttp__exchange_run(ctx);
       }
       ... backend->send(ctx) is called from inside exchange_run ...
       pstrhttp__exchange_done(ctx);                 (after sending)

   A suspended exchange returns from `exchange_run` after `park`; the
   backend calls `exchange_run` again after `unpark`. With workers the
   same happens before every run of hooks or the handler: `exchange_run`
   parks, a worker runs the steps and unparks once the body is needed or
   the response is ready, so `send` and `exchange_body` stay on the
   thread that owns the connection. A body that was
   never asked for (`ctx->input` is not READING or DONE when the response
   is sent) must be discarded by the backend, or the connection closed. */

/** Values returned by `pstrhttp__exchange_run`. */
enum pstrhttp__run {
    PSTRHTTP__RUN_OK = 0, /** The response was sent, or the step parked */
    PSTRHTTP__RUN_BODY,   /** Feed the body, then call `exchange_run` */
};

/** Starts an exchange: the request line and headers are complete.
    Copies the request into a context, routes it and returns the context,
    owned by the calling thread. Nothing runs until `exchange_run`.
    Returns NULL with errno set (ENOMEM); the backend answers 500 or 503
    itself. */
pstrhttp_ctx_t *pstrhttp__exchange_begin(
    pstrhttp_t *srv,
    const struct pstrhttp__backend *backend,
    void *conn,
    const struct pstrhttp__request *req
);

/** Runs the pipeline from where it stopped, until the response is sent,
    a step suspends or the body is needed. Returns `pstrhttp__run`. */
int pstrhttp__exchange_run(pstrhttp_ctx_t *ctx);

/** Passes a chunk of the request body; `length == 0` ends it. Only after
    `exchange_run` returned `PSTRHTTP__RUN_BODY`. Never runs hooks.
    Returns 0, or an errno code (EMSGSIZE over the limit, or the error of
    a body callback) when the core stops reading: the exchange failed,
    the backend calls `exchange_run` and discards the rest of the body,
    in either order. */
int pstrhttp__exchange_body(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
);

/** The client disconnected. `pstrhttp_aborted` reports it from now on;
    the exchange still ends with `exchange_done`. Any thread. */
void pstrhttp__exchange_aborted(pstrhttp_ctx_t *ctx);

/** Shutdown gives up on a parked exchange. Marks it aborted, then, if a
    step suspended it and `pstrhttp_resume` wasn't called yet, detaches
    it from the backend and returns true: the backend must forget `ctx`
    and close the connection (unpark it without running the exchange).
    The context lives on until the user's `pstrhttp_resume`, which
    returns it to the pool; `pstrhttp_close` waits for that. Returns
    false if the exchange is running or being resumed: the backend
    keeps waiting for it. Any thread. */
bool pstrhttp__exchange_cancel(pstrhttp_ctx_t *ctx);

/** The response was written (or failed); `ctx` returns to the pool. */
void pstrhttp__exchange_done(pstrhttp_ctx_t *ctx);

/** After `upgrade` wrote the 101: hands the connection to the WebSocket
    thread, which ends the exchange (`exchange_done`) after the `open`
    callback. `sock` is used until `release(releaseData)` is called,
    once, from that thread; the backend closes the socket then. `extra`
    holds bytes read past the request, copied here. Any thread; never
    fails (without memory it releases the socket and ends the
    exchange). */
void pstrhttp__ws_attach(
    pstrhttp_ctx_t *ctx,
    pf_socket_t sock,
    const char *extra,
    size_t extraLength,
    void (*release)(void *),
    void *releaseData
);

#endif /* PSTRHTTP_BACKEND_H */
