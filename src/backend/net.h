/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Socket helpers for backends. */

#ifndef PSTRHTTP_NET_H
#define PSTRHTTP_NET_H

#include <pstring/http.h>

#include <cpolyfill/socket.h>
#include <stdbool.h>
#include <stddef.h>

/** Binds the listening socket from the server options, or takes the
    user's (`*owned` is false: don't close it), and finds its port, 0 for
    a UNIX socket. On
    failure `*sock` is only set if `*owned`. Returns 0 or an errno code. */
int pstrhttp__listen(
    pstrhttp_t *srv, pf_socket_t *sock, bool *owned, int *port
);

/** Writes an IP address without its port, IPv4-mapped IPv6 addresses
    (dual stack) as plain IPv4; "" for other families and NULL. */
void pstrhttp__address_text(const struct sockaddr *sa, char *out, size_t size);

#endif /* PSTRHTTP_NET_H */
