/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Server-Sent Events: one thread sends the time to every open page.

        ./events [PORT]
        curl -N http://127.0.0.1:8080/events

    Shows streams that outlive their handler: the exchange stays open, no
    thread waits for it, and another thread writes when there is news. */

#include <cpolyfill/signal.h>
#include <cpolyfill/threads.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <pstring/http.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define LISTENERS_MAX 100

static const char
    page[] = "<!doctype html><title>Clock</title><h1 id=t></h1><script>\n"
             "new EventSource('/events').addEventListener('tick', "
             "e => t.textContent = e.data);\n"
             "</script>";

static struct {
    pf_mtx_t lock;
    pf_cnd_t wake;
    pstrhttp_stream_t *streams[LISTENERS_MAX];
    size_t count;
    bool stopping;
} listeners;

static int events(pstrhttp_ctx_t *ctx) {
    pstrhttp_stream_t *stream;

    pf_mtx_lock(&listeners.lock);
    if (listeners.stopping || listeners.count == LISTENERS_MAX) {
        pf_mtx_unlock(&listeners.lock);
        return pstrhttp_throw(ctx, 503, "Too many listeners");
    }
    stream = pstrhttp_stream(ctx);
    if (!stream) {
        pf_mtx_unlock(&listeners.lock);
        return -errno;
    }
    pstrhttp_set_header(ctx, "Content-Type", "text/event-stream");
    pstrhttp_set_header(ctx, "Cache-Control", "no-store");
    listeners.streams[listeners.count++] = stream; /* The ticker's now */
    pf_cnd_signal(&listeners.wake);                /* First event at once */
    pf_mtx_unlock(&listeners.lock);
    return PSTRHTTP_END;
}

/* Writes to all streams until it is told to stop, then ends them. */
static int ticker(void *arg) {
    unsigned id = 0;
    (void)arg;

    pf_mtx_lock(&listeners.lock);
    while (!listeners.stopping) {
        struct timespec next;
        char idText[16], text[32];

        pf_deadline_ns(&next, 1000000000);
        snprintf(idText, sizeof(idText), "%u", ++id);
        snprintf(text, sizeof(text), "%lld", (long long)time(NULL));

        for (size_t i = 0; i < listeners.count;) {
            pstrhttp_stream_t *s = listeners.streams[i];

            /* EAGAIN: a slow client, which misses this one. */
            if (pstrhttp_stream_event(s, "tick", idText, text) == EPIPE) {
                pstrhttp_stream_end(s); /* Gone; every stream needs it */
                listeners.streams[i] = listeners.streams[--listeners.count];
            } else {
                i++;
            }
        }
        pf_cnd_timedwait(&listeners.wake, &listeners.lock, &next);
    }
    while (listeners.count)
        pstrhttp_stream_end(listeners.streams[--listeners.count]);
    pf_mtx_unlock(&listeners.lock);
    return 0;
}

static int index_page(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(
        ctx, 200, "text/html; charset=utf-8", page, sizeof(page) - 1
    );
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", index_page);
    pstrhttp_route(root, PSTRHTTP_GET, "/events", events);
    return 0;
}

static void on_log(void *user, int level, const char *message) {
    (void)user, (void)level;
    fprintf(stderr, "%s\n", message);
}

int main(int argc, char **argv) {
    struct pstrhttp_opt opt = { 0 };
    pf_thrd_t thread;
    pstrhttp_t *srv;

    opt.address = "127.0.0.1";
    opt.port = argc > 1 ? atoi(argv[1]) : 8080;
    opt.init = init;
    opt.log = on_log;

    if (pf_mtx_init(&listeners.lock, pf_mtx_plain) != pf_thrd_success
        || pf_cnd_init(&listeners.wake) != pf_thrd_success)
        return 1;

    pf_shutdown_init(0);
    srv = pstrhttp_open(&opt);
    if (!srv || pf_thrd_create(&thread, ticker, NULL) != pf_thrd_success) {
        perror("events");
        pstrhttp_close(srv);
        return 1;
    }
    if (pstrhttp_start(srv)) {
        perror("events");
        pf_shutdown_request(PF_SIGTERM);
    } else {
        printf("http://127.0.0.1:%d\n", pstrhttp_port(srv));
        fflush(stdout);
    }

    pf_shutdown_wait(NULL); /* Ctrl+C or SIGTERM */

    /* Streams first: `pstrhttp_close` waits until all have ended. */
    pf_mtx_lock(&listeners.lock);
    listeners.stopping = true;
    pf_cnd_signal(&listeners.wake);
    pf_mtx_unlock(&listeners.lock);
    pf_thrd_join(thread, NULL);

    pstrhttp_stop(srv, 5000);
    pstrhttp_close(srv);
    pf_cnd_destroy(&listeners.wake);
    pf_mtx_destroy(&listeners.lock);
    pf_shutdown_done();
    return 0;
}
