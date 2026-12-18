/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A small HTTP to FastCGI gateway, standing in for the web server in
    front of the FastCGI backend, so it runs the same tests as the others.
*/

#ifndef PSTRHTTP_TESTS_GATEWAY_H
#define PSTRHTTP_TESTS_GATEWAY_H

/** Forwards to the FastCGI application on `port` of 127.0.0.1 from now
    on, and returns the port to send HTTP to, or -1. There is one gateway,
    started if needed; every client connection has a FastCGI connection of
    its own. */
int gateway_port(int port);

/** Stops the gateway, after all its clients closed their connections. */
void gateway_stop(void);

#endif /* PSTRHTTP_TESTS_GATEWAY_H */
