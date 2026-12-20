/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The smallest useful server: two routes, and a clean stop on Ctrl+C.

        ./hello [PORT]
        curl http://127.0.0.1:8080/hello/you */

#include <pstring/http.h>
#include <pstring/transform.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pstrhttp_t *server;

static void on_signal(int sig) {
    (void)sig;
    pstrhttp_stop(server, 5000); /* Allowed in a signal handler */
}

static int index_page(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "Try /hello/you\n", 15);
}

static int hello(pstrhttp_ctx_t *ctx) {
    const pstring_t *name = pstrhttp_param(ctx, "name");
    pstring_t *body = pstrhttp_res_body(ctx);

    /* The body is a pstring in the arena of the exchange. */
    if (pstrcats(body, "Hello, ", 0) || pstrcat(body, name)
        || pstrcats(body, "!\n", 0))
        return pstrhttp_throw(ctx, 500, "Out of memory");
    pstrhttp_set_header(ctx, "Content-Type", "text/plain; charset=utf-8");
    return PSTRHTTP_NEXT;
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", index_page);
    pstrhttp_route(root, PSTRHTTP_GET, "/hello/:name", hello);
    return 0; /* Mistakes above make `pstrhttp_open` fail */
}

static void on_log(void *user, int level, const char *message) {
    (void)user, (void)level;
    fprintf(stderr, "%s\n", message);
}

int main(int argc, char **argv) {
    struct pstrhttp_opt opt = { 0 };
    int rc;

    opt.address = "127.0.0.1";
    opt.port = argc > 1 ? atoi(argv[1]) : 8080;
    opt.init = init;
    opt.log = on_log;

    server = pstrhttp_open(&opt);
    if (!server) {
        perror("hello");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    printf("http://127.0.0.1:%d\n", pstrhttp_port(server));
    fflush(stdout);

    rc = pstrhttp_run(server); /* Until `pstrhttp_stop` */
    pstrhttp_close(server);
    if (rc)
        fprintf(stderr, "hello: %s\n", strerror(rc));
    return rc ? 1 : 0;
}
