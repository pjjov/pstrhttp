/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/** Module: FastCGI backend, for running behind a web server.

    Built in, without libfcgi, on the same event loop as the built-in
    HTTP/1.1 server: exchanges can be suspended, responses streamed, and
    `ioThreads` and `workers` mean the same. Never picked by
    `PSTRHTTP_BACKEND_AUTO`. Only the responder role exists, and a
    connection serves one request at a time, as web servers expect.

    It listens on, in this order: the socket of `PSTRHTTP_OPT_SOCKET`, the
    UNIX socket `path`, the socket the web server (or `spawn-fcgi`) passed
    as standard input, if that is a listening socket, or `address` and
    `port`. Anyone who can connect can claim to be any client, so let only
    the web server: if `FCGI_WEB_SERVER_ADDRS` is set (IP addresses,
    separated by commas), TCP connections from others are closed.

    What the web server says is trusted:
    - `REMOTE_ADDR` is the client address, `HTTPS` (not `off`) or a
      `REQUEST_SCHEME` of `https` make the request secure.
    - The target is `REQUEST_URI`, or without it `SCRIPT_NAME`,
      `PATH_INFO` and `QUERY_STRING`. Routes see the full path, whatever
      part of it the web server maps to the application.
    - Headers come from `HTTP_*`, where `-` and `_` can't be told apart:
      they are all `-` here.

    Server options:
    - TLS is the web server's: `pstrhttp_opt.tls` gives ENOTSUP, and so
      do WebSocket endpoints, which FastCGI can't carry.
    - `maxHeaders` limits all variables, with 4 KiB on top for the ones
      that aren't headers; more get 431.
    - `maxPerAddress` is ignored: connections are the web server's.
    - Streamed responses may be buffered by the web server; nginx doesn't
      if the response has `X-Accel-Buffering: no`, Apache with
      `flushpackets=on`.
*/

#ifndef PSTRING_HTTP_FASTCGI_H
#define PSTRING_HTTP_FASTCGI_H

#include <pstring/http.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Options for `pstrhttp_opt.backendOptions`. */
struct pstrhttp_fastcgi_opt {
    /** Must be `PSTRHTTP_BACKEND_FASTCGI`. */
    enum pstrhttp_backend backend;

    /** Path of a UNIX socket to listen on, or NULL. Created with the
        permissions the umask leaves, replacing a socket nobody listens on
        anymore, and removed by `pstrhttp_close`. A leading `@` means the
        abstract namespace on Linux. `pstrhttp_port` returns 0. */
    const char *path;

    /** Listen queue length of that socket, 0 for the default. */
    int backlog;
};

/** Returns a variable sent by the web server, such as `DOCUMENT_ROOT` or
    `REMOTE_USER`, valid until the end of the exchange. Names are
    case-sensitive. NULL if it wasn't sent, or with another backend. */
PSTR_API const pstring_t *pstrhttp_fastcgi_param(
    pstrhttp_ctx_t *ctx, const char *name
);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_FASTCGI_H */
