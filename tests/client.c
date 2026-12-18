/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Test client, see client.h. */

#include "client.h"

#include <cpolyfill/stdc.h>
#include <cpolyfill/threads.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int client_open(struct client *c, int port) {
    char service[16];
    int rc;

    c->len = 0;
    snprintf(service, sizeof(service), "%d", port);
    rc = pf_tcp_connect(&c->s, "127.0.0.1", service, NULL);
    if (!rc)
        rc = pf_socket_set_recv_timeout(c->s, 5000);
    return rc;
}

void client_close(struct client *c) {
    pf_socket_close(c->s);
    c->s = PF_SOCKET_INVALID;
}

int client_send(struct client *c, const char *data) {
    size_t length = strlen(data);

    while (length) {
        pf_ssize_t n = pf_send(c->s, data, length, 0);
        if (n <= 0)
            return -1;
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

int client_fill(struct client *c) {
    pf_ssize_t n;

    if (c->len == sizeof(c->buf))
        return -1;
    n = pf_recv(c->s, c->buf + c->len, sizeof(c->buf) - c->len, 0);
    if (n < 0)
        return -1;
    c->len += (size_t)n;
    return n > 0;
}

/* Finds a header in a block of `Name: value\r\n` lines, ignoring case,
   and copies its value to a buffer of the calling thread. */
static const char *find_header(const char *head, const char *name) {
    static PF_THREAD_LOCAL char value[512];
    size_t length = strlen(name);
    const char *line = head;

    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t i;

        for (i = 0; i < length; i++) {
            char a = line[i], b = name[i];
            if (a >= 'A' && a <= 'Z')
                a += 32;
            if (b >= 'A' && b <= 'Z')
                b += 32;
            if (a != b)
                break;
        }

        if (i == length && line[length] == ':') {
            const char *v = line + length + 1;
            size_t n;

            while (*v == ' ')
                v++;
            n = eol ? (size_t)(eol - v) : strlen(v);
            if (n >= sizeof(value))
                n = sizeof(value) - 1;
            memcpy(value, v, n);
            value[n] = '\0';
            return value;
        }
        line = eol ? eol + 2 : NULL;
    }
    return NULL;
}

const char *head_end(const struct client *c) {
    for (size_t i = 0; i + 4 <= c->len; i++) {
        if (memcmp(c->buf + i, "\r\n\r\n", 4) == 0)
            return c->buf + i;
    }
    return NULL;
}

int client_read(struct client *c, struct reply *r, bool head) {
    const char *end, *cl;
    size_t headLength, bodyLength = 0;
    bool untilClose = false;
    int rc;

    memset(r, 0, sizeof(*r));
    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return -1;
    }

    headLength = (size_t)(end - c->buf) + 4;
    if (headLength >= sizeof(r->head)
        || sscanf(c->buf, "HTTP/1.%*d %d", &r->status) != 1)
        return -1;
    memcpy(r->head, c->buf, headLength);
    r->head[headLength] = '\0';

    cl = find_header(strstr(r->head, "\r\n") + 2, "Content-Length");
    if (head || r->status == 204 || r->status == 304)
        bodyLength = 0;
    else if (cl)
        bodyLength = (size_t)strtoull(cl, NULL, 10);
    else
        untilClose = true;

    for (;;) {
        if (!untilClose && c->len - headLength >= bodyLength)
            break;
        rc = client_fill(c);
        if (rc < 0)
            return -1;
        if (rc == 0) {
            if (!untilClose)
                return -1;
            bodyLength = c->len - headLength;
            break;
        }
    }

    if (bodyLength >= sizeof(r->body))
        return -1;
    memcpy(r->body, c->buf + headLength, bodyLength);
    r->body[bodyLength] = '\0';
    r->bodyLength = bodyLength;

    /* Keep what follows, for the next response on this connection. */
    memmove(
        c->buf,
        c->buf + headLength + bodyLength,
        c->len - headLength - bodyLength
    );
    c->len -= headLength + bodyLength;
    return 0;
}

const char *reply_header(const struct reply *r, const char *name) {
    const char *first = strstr(r->head, "\r\n");
    return first ? find_header(first + 2, name) : NULL;
}

int fetch(int port, const char *request, struct reply *r) {
    struct client c;
    int rc;

    if (client_open(&c, port))
        return -1;
    rc = client_send(&c, request);
    if (!rc)
        rc = client_read(&c, r, strncmp(request, "HEAD ", 5) == 0);
    client_close(&c);
    return rc;
}

void sleep_ms(long ms) {
    pf_thrd_sleep(
        &(struct timespec) { ms / 1000, (ms % 1000) * 1000000 }, NULL
    );
}

void consume(struct client *c, size_t n) {
    memmove(c->buf, c->buf + n, c->len - n);
    c->len -= n;
}

/* Reads one CRLF-terminated line, without the CRLF. */
static int read_line(struct client *c, char *line, size_t size) {
    for (;;) {
        for (size_t i = 0; i + 1 < c->len; i++) {
            if (c->buf[i] == '\r' && c->buf[i + 1] == '\n') {
                if (i >= size)
                    return -1;
                memcpy(line, c->buf, i);
                line[i] = '\0';
                consume(c, i + 2);
                return 0;
            }
        }
        if (client_fill(c) <= 0)
            return -1;
    }
}

int read_chunked(struct client *c, struct reply *r, pstring_t *body) {
    const char *end, *te;
    char line[64];
    size_t headLength;

    memset(r, 0, sizeof(*r));
    while (!(end = head_end(c))) {
        if (client_fill(c) <= 0)
            return -1;
    }
    headLength = (size_t)(end - c->buf) + 4;
    if (headLength >= sizeof(r->head)
        || sscanf(c->buf, "HTTP/1.%*d %d", &r->status) != 1)
        return -1;
    memcpy(r->head, c->buf, headLength);
    r->head[headLength] = '\0';
    consume(c, headLength);

    te = reply_header(r, "Transfer-Encoding");
    if (!te || strcmp(te, "chunked") != 0)
        return -1;

    for (;;) {
        size_t size;

        if (read_line(c, line, sizeof(line)))
            return -1;
        size = (size_t)strtoull(line, NULL, 16);
        if (size == 0)
            return read_line(c, line, sizeof(line)); /* No trailers */

        while (size) {
            size_t take;

            if (!c->len && client_fill(c) <= 0)
                return -1;
            take = c->len < size ? c->len : size;
            if (pstrcatb(body, c->buf, take))
                return -1;
            consume(c, take);
            size -= take;
        }
        if (read_line(c, line, sizeof(line)) || line[0])
            return -1;
    }
}
