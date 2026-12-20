/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A chat room over WebSockets, with its page built in.

        ./chat [PORT]      then open it in two browser windows

    Every WebSocket callback of a server runs on one thread, one at a time,
    so the list of people needs no lock. Callbacks must not block: sending
    only queues. */

#include <cpolyfill/signal.h>
#include <errno.h>
#include <pstring/http.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char
    page[] = "<!doctype html><meta charset=utf-8><title>Chat</title>"
             "<form id=f><input id=m autofocus autocomplete=off></form>"
             "<ul id=l></ul><script>\n"
             "const ws = new WebSocket(`ws://${location.host}/chat`);\n"
             "ws.onmessage = e => {\n"
             "  const li = document.createElement('li');\n"
             "  li.textContent = e.data;\n"
             "  l.prepend(li);\n"
             "};\n"
             "f.onsubmit = e => { e.preventDefault(); ws.send(m.value); "
             "m.value = ''; };\n"
             "</script>";

struct person {
    pstrhttp_ws_t *ws;
    int number;
    struct person *next;
};

static struct person *people;
static int numbers;

static void broadcast(const char *text, size_t length) {
    for (struct person *p = people; p; p = p->next) {
        /* Someone too slow to read misses messages, the others don't
           wait. */
        pstrhttp_ws_send(p->ws, PSTRHTTP_WS_TEXT, text, length);
    }
}

static void announce(const struct person *p, const char *what) {
    char text[64];
    int n = snprintf(text, sizeof(text), "* %d %s", p->number, what);
    broadcast(text, (size_t)n);
}

static int on_open(pstrhttp_ws_t *ws, pstrhttp_ctx_t *ctx) {
    struct person *p = malloc(sizeof(*p));
    (void)ctx;

    if (!p)
        return ENOMEM;
    p->ws = ws;
    p->number = ++numbers;
    p->next = people;
    people = p;
    pstrhttp_ws_set_data(ws, p);
    announce(p, "joined");
    return 0;
}

static int on_message(
    pstrhttp_ws_t *ws,
    enum pstrhttp_ws_type type,
    const char *data,
    size_t length
) {
    struct person *p = pstrhttp_ws_data(ws);
    pstring_t line = { 0 };
    char prefix[32];

    if (type != PSTRHTTP_WS_TEXT)
        return 0;
    snprintf(prefix, sizeof(prefix), "%d: ", p->number);
    if (!pstrcats(&line, prefix, 0) && !pstrcatb(&line, data, length))
        broadcast(pstrbuf(&line), pstrlen(&line));
    pstrfree(&line);
    return 0;
}

static void on_close(pstrhttp_ws_t *ws, int code, const pstring_t *reason) {
    struct person *p = pstrhttp_ws_data(ws), **at = &people;
    (void)code, (void)reason;

    while (*at != p)
        at = &(*at)->next;
    *at = p->next;
    announce(p, "left");
    free(p);
}

/* Browsers let any page connect to any WebSocket, so only take our own:
   `Origin` must be `http://` and the `Host` the page was loaded from. */
static int same_origin(pstrhttp_ctx_t *ctx) {
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    const pstring_t *host = pstrhttp_header(ctx, "Host", 0);

    if (!origin) /* Not a browser */
        return PSTRHTTP_NEXT;
    if (host && pstrlen(origin) == pstrlen(host) + 7
        && memcmp(pstrbuf(origin), "http://", 7) == 0
        && memcmp(pstrbuf(origin) + 7, pstrbuf(host), pstrlen(host)) == 0)
        return PSTRHTTP_NEXT;
    return pstrhttp_throw(ctx, 403, "Wrong origin");
}

static const struct pstrhttp_ws_vt chat = { on_open, on_message, on_close };

static int index_page(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(
        ctx, 200, "text/html; charset=utf-8", page, sizeof(page) - 1
    );
}

static int init(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *ws;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/", index_page);
    ws = pstrhttp_ws(root, "/chat", &chat);
    pstrhttp_use(ws, PSTRHTTP_PHASE_BEFORE, same_origin);
    return 0;
}

static void on_log(void *user, int level, const char *message) {
    (void)user, (void)level;
    fprintf(stderr, "%s\n", message);
}

int main(int argc, char **argv) {
    struct pstrhttp_opt opt = { 0 };
    pstrhttp_t *srv;

    opt.address = "127.0.0.1";
    opt.port = argc > 1 ? atoi(argv[1]) : 8080;
    opt.limits.maxWsMessage = 4096;
    opt.init = init;
    opt.log = on_log;

    pf_shutdown_init(0);
    srv = pstrhttp_open(&opt);
    if (!srv || pstrhttp_start(srv)) {
        perror("chat");
        pstrhttp_close(srv);
        return 1;
    }
    printf("http://127.0.0.1:%d\n", pstrhttp_port(srv));
    fflush(stdout);

    pf_shutdown_wait(NULL); /* Ctrl+C or SIGTERM */
    pstrhttp_stop(srv, 5000);
    pstrhttp_close(srv);
    pf_shutdown_done();
    return 0;
}
