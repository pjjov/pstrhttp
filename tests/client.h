/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A minimal blocking HTTP client for the backend tests, on 127.0.0.1.
    Functions return 0, or -1 on failure (with a timeout of 5 seconds),
    unless they say otherwise. */

#ifndef PSTRHTTP_TESTS_CLIENT_H
#define PSTRHTTP_TESTS_CLIENT_H

#include <cpolyfill/socket.h>
#include <pstring/core.h>
#include <stdbool.h>
#include <stddef.h>

struct client {
    pf_socket_t s;
    char buf[32768];
    size_t len;
};

struct reply {
    int status;
    char head[4096];
    char body[8192];
    size_t bodyLength;
};

int client_open(struct client *c, int port);
void client_close(struct client *c);
int client_send(struct client *c, const char *data);

/** Reads more bytes into the buffer: 1, 0 at the end of the stream, or -1
    on error or timeout. */
int client_fill(struct client *c);

/** Returns the end of the response head in the buffer, or NULL. */
const char *head_end(const struct client *c);

/** Drops `n` bytes from the front of the buffer. */
void consume(struct client *c, size_t n);

/** Reads one response, framed by `Content-Length` or the end of the
    connection. `head` is true for a HEAD request: no body. What follows
    stays in the buffer. */
int client_read(struct client *c, struct reply *r, bool head);

/** Reads a chunked response, of any length, into `body`. Fails if the
    connection ends before the last chunk. */
int read_chunked(struct client *c, struct reply *r, pstring_t *body);

/** Returns a header of a reply, in a buffer of the calling thread, or
    NULL. */
const char *reply_header(const struct reply *r, const char *name);

/** One request on a new connection. */
int fetch(int port, const char *request, struct reply *r);

void sleep_ms(long ms);

#endif /* PSTRHTTP_TESTS_CLIENT_H */
