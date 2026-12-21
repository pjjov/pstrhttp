/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Socket helpers shared by the backends that listen themselves. */

#include "backend/net.h"
#include "backend/backend.h"
#include "core/server.h"

#include <cpolyfill/errno.h>
#include <errno.h>
#include <stdio.h>

int pstrhttp__listen(
    pstrhttp_t *srv, pf_socket_t *sock, bool *owned, int *port
) {
    const struct pstrhttp_opt *opt = &srv->opt;
    pf_sockaddr_t addr;
    char service[16];
    const char *host;
    int rc;

    *owned = false;
    if (opt->flags & PSTRHTTP_OPT_SOCKET) {
        *sock = (pf_socket_t)opt->socket;
    } else {
        if (opt->port < 0 || opt->port > 65535)
            return EINVAL;

        /* No address: IPv4 only, or both with PSTRHTTP_OPT_IPV6. */
        host = opt->address;
        if (!host && !(opt->flags & PSTRHTTP_OPT_IPV6))
            host = "0.0.0.0";

        snprintf(service, sizeof(service), "%d", opt->port);
        rc = pf_tcp_listen(sock, host, service, 0);
        if (rc) {
            pstrhttp__log(
                srv,
                PSTRHTTP_LOG_ERROR,
                "can't listen on %s port %d: %s",
                host ? host : "[::]",
                opt->port,
                pf_strerror(rc)
            );
            return pstrhttp__errno(rc);
        }
        *owned = true;
    }

    rc = pf_getsockname(*sock, &addr);
    if (rc)
        return pstrhttp__errno(rc);

    rc = pf_sockaddr_port(&addr);
    *port = rc > 0 ? rc : 0; /* A UNIX socket has none */
    return 0;
}
