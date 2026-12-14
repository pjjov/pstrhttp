/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libwebsockets backend.

    Installed only when the library is built with this backend. Include
    `<libwebsockets.h>` yourself to use the native handles.
*/

#ifndef PSTRING_HTTP_LWS_H
#define PSTRING_HTTP_LWS_H

#include <pstring/http.h>

#ifdef __cplusplus
extern "C" {
#endif

struct lws;
struct lws_context;

/** Options for `pstrhttp_opt.backendOptions`. */
struct pstrhttp_lws_opt {
    /** Must be `PSTRHTTP_BACKEND_LWS`. */
    enum pstrhttp_backend backend;

    /** `LWS_SERVER_OPTION_*` values added to the ones pstrhttp sets. */
    unsigned long long options;

    /** Name of the virtual host, NULL for "default". */
    const char *vhostName;
};

/** Returns the context of a running server, or NULL. */
PSTR_API struct lws_context *pstrhttp_lws_context(pstrhttp_t *srv);

/** Returns the connection of an exchange or WebSocket, or NULL with
    another backend. `ws` is used when `ctx` is NULL.
*/
PSTR_API struct lws *pstrhttp_lws_wsi(pstrhttp_ctx_t *ctx, pstrhttp_ws_t *ws);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_LWS_H */
