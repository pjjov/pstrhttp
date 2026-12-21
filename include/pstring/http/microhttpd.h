/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/** Module: libmicrohttpd backend (libmicrohttpd 1.0 or later).

    Installed only when the library is built with this backend. Include
    `<microhttpd.h>` yourself to use the native handles.

    How the server options map to the daemon:
    - The listening socket is bound by `pstrhttp_open` and the daemon
      starts in `pstrhttp_run` or `pstrhttp_start`, with its own polling
      thread, or a pool of `ioThreads` threads. `pstrhttp_run` blocks the
      calling thread until `pstrhttp_stop`.
    - Without `address`, the server listens on every IPv4 address, or on
      IPv6 and IPv4 with `PSTRHTTP_OPT_IPV6`.
    - libmicrohttpd has one inactivity timeout: the longest of
      `headerTimeoutMs`, `bodyTimeoutMs` and `idleTimeoutMs`, rounded up
      to seconds. The ones that aren't set count with their defaults, so
      a timeout below 60 seconds needs all three.
    - `maxHeaders` sets the connection memory limit (`maxHeaders` plus
      16 KiB, at least 32 KiB), which holds the request line, headers and
      buffers; larger requests get 431 (414 for a long target).
    - `maxConnections` and `maxPerAddress` are the daemon's connection
      limits.
    - TLS needs `certFile` and `keyFile`, and a libmicrohttpd built with
      TLS (ENOTSUP otherwise).
    - A request with a body that wasn't read (an error before the body
      stage) gets its response, then the connection is closed.
    - Stopping waits for parked exchanges to be resumed, since
      libmicrohttpd can't stop with suspended connections.
*/

#ifndef PSTRING_HTTP_MICROHTTPD_H
#define PSTRING_HTTP_MICROHTTPD_H

#include <pstring/http.h>

#ifdef __cplusplus
extern "C" {
#endif

struct MHD_Daemon;
struct MHD_Connection;
struct MHD_OptionItem;

/** Options for `pstrhttp_opt.backendOptions`. */
struct pstrhttp_microhttpd_opt {
    /** Must be `PSTRHTTP_BACKEND_MICROHTTPD`. */
    enum pstrhttp_backend backend;

    /** `MHD_FLAG` values added to the ones pstrhttp sets. Flags that
        conflict with the server options (`MHD_USE_THREAD_PER_CONNECTION`,
        `MHD_USE_NO_LISTEN_SOCKET`) make `pstrhttp_open` fail with
        EINVAL. */
    unsigned int flags;

    /** Extra daemon options, ended by `MHD_OPTION_END`, or NULL.
        Applied after the ones derived from the server options. */
    const struct MHD_OptionItem *options;
};

/** Returns the daemon of a running server, or NULL. */
PSTR_API struct MHD_Daemon *pstrhttp_microhttpd_daemon(pstrhttp_t *srv);

/** Returns the connection of an exchange, or NULL with another backend. */
PSTR_API struct MHD_Connection *pstrhttp_microhttpd_connection(
    pstrhttp_ctx_t *ctx
);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_MICROHTTPD_H */
