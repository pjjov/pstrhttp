/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI backend (libfcgi).

    Installed only when the library is built with this backend. The web
    server in front handles TLS, so `pstrhttp_opt.tls` is ignored, and
    WebSocket endpoints make `pstrhttp_open` fail with ENOTSUP.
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

    /** Path of a UNIX socket or `:port` to listen on, or NULL to use the
        socket inherited from the web server (`FCGI_LISTENSOCK_FILENO`).
        Overrides `address` and `port`. */
    const char *bind;

    /** Listen queue length, 0 for the default. */
    int backlog;
};

/** Returns the `FCGX_Request *` of an exchange, or NULL with another
    backend. Include `<fcgiapp.h>` to use it.
*/
PSTR_API void *pstrhttp_fastcgi_request(pstrhttp_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_FASTCGI_H */
