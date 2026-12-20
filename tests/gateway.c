/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Test gateway, see gateway.h. A thread per client connection, blocking
    writes, and poll to read from whichever side has something: just what
    the tests need. */

#include "gateway.h"

#include "proto/fcgi.h"
#include "proto/h1.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct side {
    pf_socket_t s;
    char buf[66000]; /* More than any record */
    size_t pos, len;
};

struct relay {
    struct side client, app;
    bool head;       /** A HEAD request */
    bool chunked;    /** Towards the client */
    bool started;    /** The response head was sent */
    char res[16384]; /** The head, until it is complete */
    size_t resLength;
    struct pstrhttp__h1_request req;
};

static PF_ATOMIC(int) target;
static int listenPort;
static pf_socket_t listener;
static pf_thrd_t acceptor;
static PF_ATOMIC(int) stopping;
static PF_ATOMIC(int) relays; /** Running threads */

static size_t left(const struct side *s) { return s->len - s->pos; }

/* Returns 1, or 0 at the end or on error. */
static int fill(struct side *s) {
    pf_ssize_t n;

    memmove(s->buf, s->buf + s->pos, left(s));
    s->len -= s->pos;
    s->pos = 0;
    if (s->len == sizeof(s->buf))
        return 1;
    n = pf_recv(s->s, s->buf + s->len, sizeof(s->buf) - s->len, 0);
    if (n <= 0)
        return 0;
    s->len += (size_t)n;
    return 1;
}

static bool put(struct side *s, const char *data, size_t n) {
    while (n) {
        pf_ssize_t k = pf_send(s->s, data, n, 0);
        if (k <= 0)
            return false;
        data += k;
        n -= (size_t)k;
    }
    return true;
}

static bool put_record(struct relay *r, int type, const char *data, size_t n) {
    char h[8];

    do {
        size_t k = n < PSTRHTTP__FCGI_CONTENT_MAX ? n
                                                  : PSTRHTTP__FCGI_CONTENT_MAX;
        pstrhttp__fcgi_header(h, type, 1, k);
        if (!put(&r->app, h, 8) || !put(&r->app, data, k))
            return false;
        data += k;
        n -= k;
    } while (n);
    return true;
}

static size_t put_pair(
    char *out, const char *name, size_t n, const char *value, size_t v
) {
    char *p = out;

    *p++ = (char)n; /* Short enough */
    *p++ = (char)(0x80 | v >> 24);
    *p++ = (char)(v >> 16);
    *p++ = (char)(v >> 8);
    *p++ = (char)v;
    memcpy(p, name, n);
    memcpy(p + n, value, v);
    return 5 + n + v;
}

static size_t put_var(char *out, const char *name, const char *v, size_t n) {
    return put_pair(out, name, strlen(name), v, n);
}

/* Sends BEGIN_REQUEST and the variables, like nginx does. */
static bool start_request(struct relay *r) {
    static const char begin[8] = { 0, 1, PSTRHTTP__FCGI_KEEP_CONN };
    static const struct {
        const char *header, *name;
    } extra[] = { { "content-length", "CONTENT_LENGTH" },
                  { "content-type", "CONTENT_TYPE" } };
    struct pstrhttp__h1_request *q = &r->req;
    char *vars = malloc(65536);
    size_t n = 0;
    bool ok;

    if (!vars)
        return false;
    n += put_var(
        vars + n, "REQUEST_METHOD", pstrbuf(&q->method), pstrlen(&q->method)
    );
    n += put_var(
        vars + n, "REQUEST_URI", pstrbuf(&q->target), pstrlen(&q->target)
    );
    n += put_var(vars + n, "REMOTE_ADDR", "127.0.0.1", 9);
    for (size_t i = 0; i < q->count; i++) {
        const pstring_t *h = &q->names[i], *v = &q->values[i];
        char name[128] = "HTTP_";
        size_t k = pstrlen(h);

        if (k > 100)
            continue;
        for (size_t j = 0; j < k; j++) {
            char c = pstrbuf(h)[j];
            if (c >= 'a' && c <= 'z')
                c -= 32;
            name[5 + j] = c == '-' ? '_' : c;
        }
        n += put_pair(vars + n, name, 5 + k, pstrbuf(v), pstrlen(v));
        for (size_t j = 0; j < sizeof(extra) / sizeof(*extra); j++) {
            if (strcmp(name + 5, extra[j].name) == 0)
                n += put_var(vars + n, extra[j].name, pstrbuf(v), pstrlen(v));
        }
    }

    ok = put_record(r, PSTRHTTP__FCGI_BEGIN_REQUEST, begin, 8)
        && put_record(r, PSTRHTTP__FCGI_PARAMS, vars, n)
        && put_record(r, PSTRHTTP__FCGI_PARAMS, NULL, 0);
    free(vars);
    return ok;
}

static bool put_body(struct relay *r, const char *data, size_t n) {
    char size[32];

    if (r->head || !n)
        return true;
    if (!r->chunked)
        return put(&r->client, data, n);
    snprintf(size, sizeof(size), "%zx\r\n", n);
    return put(&r->client, size, strlen(size)) && put(&r->client, data, n)
        && put(&r->client, "\r\n", 2);
}

/* Forwards STDOUT; the head goes out as HTTP once it is complete. */
static bool from_stdout(struct relay *r, const char *data, size_t n) {
    char line[128], *end, *first;
    int status;

    if (r->started)
        return put_body(r, data, n);
    if (n >= sizeof(r->res) - r->resLength)
        return false;
    memcpy(r->res + r->resLength, data, n);
    r->resLength += n;
    r->res[r->resLength] = '\0';
    end = strstr(r->res, "\r\n\r\n");
    if (!end)
        return true;

    /* The status comes first; the rest is a header block already. */
    if (sscanf(r->res, "Status: %d", &status) != 1)
        return false;
    first = strstr(r->res, "\r\n") + 2;
    r->started = true;
    r->chunked = !strstr(first, "Content-Length:") && status != 204
        && status != 304;
    snprintf(line, sizeof(line), "HTTP/1.1 %d X\r\n", status);
    return put(&r->client, line, strlen(line))
        && put(&r->client, first, (size_t)(end + 2 - first))
        && (!r->chunked
            || put(&r->client, "Transfer-Encoding: chunked\r\n", 28))
        && put(&r->client, "\r\n", 2)
        && put_body(r, end + 4, r->resLength - (size_t)(end + 4 - r->res));
}

/* Forwards one request and its response. Returns false to hang up. */
static bool relay_one(struct relay *r) {
    struct pstrhttp__h1_scan scan;
    struct pstrhttp__h1_chunked decoder = { 0 };
    uint64_t body;
    bool sent, done = false;
    int rc;

    pstrhttp__h1_scan_init(&scan, 16384);
    while ((rc = pstrhttp__h1_scan(
                &scan, r->client.buf + r->client.pos, left(&r->client)
            ))
           == PSTRHTTP__H1_MORE) {
        if (!fill(&r->client))
            return false;
    }
    if (rc
        || pstrhttp__h1_parse(
            &r->req,
            r->client.buf + r->client.pos + scan.start,
            scan.pos - scan.start
        ))
        return false;
    r->head = pstrlen(&r->req.method) == 4
        && memcmp(pstrbuf(&r->req.method), "HEAD", 4) == 0;
    r->started = r->chunked = false;
    r->resLength = 0;
    if (!start_request(r))
        return false;
    r->client.pos += scan.pos;
    body = r->req.hasLength ? r->req.length : 0;
    sent = false;

    while (!sent || !done) {
        pf_pollfd_t fds[2] = { { .fd = r->client.s, .events = POLLIN },
                               { .fd = r->app.s, .events = POLLIN } };

        while (!sent) {
            const char *data = r->client.buf + r->client.pos;
            size_t n = left(&r->client), used;

            if (r->req.chunked) {
                if (!n)
                    break;
                rc = pstrhttp__h1_chunked_next(
                    &decoder, data, n, &used, &data, &n
                );
                if (rc > 0)
                    return false;
                r->client.pos += used;
                sent = rc == PSTRHTTP__H1_DONE;
            } else {
                if (n > body)
                    n = (size_t)body;
                r->client.pos += n;
                body -= n;
                sent = !body;
                if (!n && !sent)
                    break;
            }
            if ((n && !put_record(r, PSTRHTTP__FCGI_STDIN, data, n))
                || (sent && !put_record(r, PSTRHTTP__FCGI_STDIN, NULL, 0)))
                return false;
        }

        /* Whole records; the buffer holds the longest one. */
        while (!done && left(&r->app) >= 8) {
            const char *h = r->app.buf + r->app.pos;
            size_t n = (size_t)(unsigned char)h[4] << 8 | (unsigned char)h[5];
            size_t all = 8 + n + (unsigned char)h[6];

            if (left(&r->app) < all)
                break;
            if (h[1] == PSTRHTTP__FCGI_END_REQUEST)
                done = true;
            else if (h[1] != PSTRHTTP__FCGI_STDOUT || !from_stdout(r, h + 8, n))
                return false;
            r->app.pos += all;
        }
        if (done && r->chunked && !r->head && !put(&r->client, "0\r\n\r\n", 5))
            return false;
        if (done) {
            r->chunked = false;
            if (sent)
                break;
        }

        if (pf_poll(fds, 2, NULL) < 0)
            return false;
        if (fds[1].revents && !fill(&r->app))
            return false;
        if (fds[0].revents && !fill(&r->client))
            return false; /* The client left */
    }
    return true;
}

static int relay_main(void *arg) {
    struct relay *r = arg;
    char service[16];

    snprintf(service, sizeof(service), "%d", PF_ATOMIC_LOAD(&target));
    if (pf_tcp_connect(&r->app.s, "127.0.0.1", service, NULL) == 0) {
        while (relay_one(r))
            ;
        pf_socket_close(r->app.s);
    }
    pf_socket_close(r->client.s);
    free(r);
    PF_ATOMIC_FETCH_SUB(&relays, 1);
    return 0;
}

static int accept_main(void *arg) {
    pf_socket_t s;
    (void)arg;

    while (pf_accept(listener, &s, NULL, 0) == 0) {
        struct relay *r;
        pf_thrd_t thread;

        if (PF_ATOMIC_LOAD(&stopping)) {
            pf_socket_close(s);
            break;
        }
        r = calloc(1, sizeof(*r));
        if (!r) {
            pf_socket_close(s);
            continue;
        }
        r->client.s = s;
        PF_ATOMIC_FETCH_ADD(&relays, 1);
        if (pf_thrd_create(&thread, relay_main, r) == pf_thrd_success) {
            pf_thrd_detach(thread);
        } else {
            PF_ATOMIC_FETCH_SUB(&relays, 1);
            pf_socket_close(s);
            free(r);
        }
    }
    return 0;
}

void gateway_stop(void) {
    char service[16];
    pf_socket_t s;

    if (!listenPort)
        return;
    PF_ATOMIC_STORE(&stopping, 1);
    snprintf(service, sizeof(service), "%d", listenPort);
    if (pf_tcp_connect(&s, "127.0.0.1", service, NULL) == 0) {
        pf_thrd_join(acceptor, NULL);
        pf_socket_close(s);
    }
    pf_socket_close(listener);
    while (PF_ATOMIC_LOAD(&relays))
        pf_thrd_yield();
    listenPort = 0;
    PF_ATOMIC_STORE(&stopping, 0);
}

int gateway_port(int port) {
    PF_ATOMIC_STORE(&target, port);
    if (!listenPort) {
        pf_sockaddr_t addr;

        if (pf_tcp_listen(&listener, "127.0.0.1", "0", 0)
            || pf_getsockname(listener, &addr)
            || pf_thrd_create(&acceptor, accept_main, NULL) != pf_thrd_success)
            return -1;
        listenPort = pf_sockaddr_port(&addr);
    }
    return listenPort;
}
