/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libmicrohttpd backend.

    Installed only when the library is built with this backend. Include
    `<microhttpd.h>` yourself to use the native handles.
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
        conflict with the server options make `pstrhttp_open` fail. */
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
