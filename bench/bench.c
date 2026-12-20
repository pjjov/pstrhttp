/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Throughput of the backends, over loopback connections from client
    threads in the same process. Client and server share the CPU, so the
    numbers compare backends and changes, not other people's servers.

    Every client thread keeps some connections open. In a round it sends a
    batch of requests on each, then reads all the responses. Batches above
    one request (--pipeline) leave less time in the kernel and show more of
    the library.

    The `dispatch` rows run `hello` through `pstrhttp_dispatch`, without
    sockets, on as many threads as there are I/O threads: the pipeline
    alone, and the worst case for anything the threads share. */

#include <cpolyfill/argparse.h>
#include <cpolyfill/atomic.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/threads.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <pstring/http.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BODY_SIZE ((size_t)64 << 10)
#define FILE_SIZE ((size_t)1 << 20)
#define ECHO_SIZE 4096

struct config {
    int ioThreads; /* 0: 1, 2 and 4 */
    int workers;
    int clients;
    int connections; /* Per client thread */
    int pipeline;
    double seconds;
};

struct scenario {
    const char *name;
    const char *head; /* Request head, without the empty line */
    size_t bodyLength;
};

static const struct scenario scenarios[] = {
    { "hello", "GET /hello HTTP/1.1\r\nHost: x\r\n", 0 },
    { "routed",
      "GET /api/v1/users/42/posts/7?page=2 HTTP/1.1\r\nHost: x\r\n"
      "User-Agent: bench\r\nAccept: */*\r\nAccept-Encoding: gzip\r\n"
      "Accept-Language: en\r\nCookie: a=1; b=2\r\n",
      0 },
    { "echo-4k", "POST /echo HTTP/1.1\r\nHost: x\r\n", ECHO_SIZE },
    { "body-64k", "GET /body HTTP/1.1\r\nHost: x\r\n", 0 },
    { "file-1m", "GET /file HTTP/1.1\r\nHost: x\r\n", 0 },
};

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

static char file_path[600];
static char filler[BODY_SIZE];

static int hello(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "Hello, world!", 13);
}

static int pass(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return PSTRHTTP_NEXT;
}

static int routed(pstrhttp_ctx_t *ctx) {
    const pstring_t *page = pstrhttp_query(ctx, "page", 0);
    int64_t user, post;
    char text[64];
    int n;

    if (!page || pstrhttp_param_int(ctx, "user", &user)
        || pstrhttp_param_int(ctx, "post", &post))
        return pstrhttp_throw(ctx, 400, "Bad request");
    n = snprintf(text, sizeof(text), "%d %d", (int)user, (int)post);
    return pstrhttp_send(ctx, 200, NULL, text, (size_t)n);
}

static int echo(pstrhttp_ctx_t *ctx) {
    const pstring_t *body = pstrhttp_body(ctx);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(body), pstrlen(body));
}

static int body(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, filler, sizeof(filler));
}

static int file(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send_file(ctx, file_path, 0);
}

static int init(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *api, *v1;
    (void)user;

    pstrhttp_route(root, PSTRHTTP_GET, "/hello", hello);
    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_route(root, PSTRHTTP_GET, "/body", body);
    pstrhttp_route(root, PSTRHTTP_GET, "/file", file);

    api = pstrhttp_group(root, "/api");
    pstrhttp_use(api, PSTRHTTP_PHASE_BEFORE, pass);
    pstrhttp_use(api, PSTRHTTP_PHASE_AFTER, pass);
    v1 = pstrhttp_group(api, "/v1");
    pstrhttp_use(v1, PSTRHTTP_PHASE_BEFORE, pass);
    pstrhttp_route(v1, PSTRHTTP_GET, "/users/:user/posts/:post", routed);
    pstrhttp_route(v1, PSTRHTTP_GET, "/users/:user", routed);
    pstrhttp_route(v1, PSTRHTTP_GET, "/status", hello);
    return 0;
}

static void log_error(void *user, int level, const char *message) {
    (void)user;
    if (level >= PSTRHTTP_LOG_WARN)
        fprintf(stderr, "%s\n", message);
}

static pstrhttp_t *server_open(
    const struct config *cfg, enum pstrhttp_backend backend, int ioThreads
) {
    struct pstrhttp_opt opt = { 0 };

    opt.backend = backend;
    opt.address = "127.0.0.1";
    opt.ioThreads = (unsigned)ioThreads;
    opt.workers = (unsigned)cfg->workers;
    opt.init = init;
    opt.log = log_error;
    return pstrhttp_open(&opt);
}

/* ------------------------------------------------------------------------ */
/* Clients                                                                  */
/* ------------------------------------------------------------------------ */

struct run {
    pstrhttp_t *srv;
    int connections;
    int pipeline;
    const char *request; /* One, followed by room for nothing */
    size_t requestLength;
    char *batch; /* `pipeline` of them */
    PF_ATOMIC(int) counting;
    PF_ATOMIC(int) stop;
};

struct client {
    struct run *run;
    pf_thrd_t thread;
    uint64_t requests; /* While `counting` */
    int failed;
};

static int send_all(pf_socket_t s, const char *data, size_t length) {
    while (length) {
        pf_ssize_t n = pf_send(s, data, length, 0);
        if (n <= 0)
            return -1;
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

static int receive(pf_socket_t s, char *buf, size_t size, size_t length) {
    while (length) {
        pf_ssize_t n = pf_recv(s, buf, length < size ? length : size, 0);
        if (n <= 0)
            return -1;
        length -= (size_t)n;
    }
    return 0;
}

/* Sends one request and returns the size of the whole response, which is
   the same every time, or 0 on failure. */
static size_t measure(const struct run *r, pf_socket_t s, char *buf, size_t n) {
    size_t got = 0, total;
    const char *end, *length;

    if (send_all(s, r->request, r->requestLength))
        return 0;
    do {
        pf_ssize_t rc = pf_recv(s, buf + got, n - 1 - got, 0);
        if (rc <= 0)
            return 0;
        got += (size_t)rc;
        buf[got] = '\0';
    } while (!(end = strstr(buf, "\r\n\r\n")));

    length = strstr(buf, "Content-Length: ");
    if (strncmp(buf, "HTTP/1.1 200", 12) != 0 || !length || length > end)
        return 0;
    total = (size_t)(end - buf) + 4 + strtoul(length + 16, NULL, 10);
    return receive(s, buf, n, total - got) ? 0 : total;
}

static int client_main(void *arg) {
    struct client *c = arg;
    struct run *r = c->run;
    size_t count = (size_t)r->connections, opened = 0, response = 0;
    size_t size = (size_t)256 << 10;
    pf_socket_t *socks = calloc(count, sizeof(*socks));
    char *buf = malloc(size), service[16];

    c->failed = 1;
    if (!socks || !buf)
        goto done;

    snprintf(service, sizeof(service), "%d", pstrhttp_port(r->srv));
    for (; opened < count; opened++) {
        if (pf_tcp_connect(&socks[opened], "127.0.0.1", service, NULL))
            goto done;
        pf_socket_set_recv_timeout(socks[opened], 10000);
        response = measure(r, socks[opened], buf, size);
        if (!response) {
            opened++;
            goto done;
        }
    }

    while (!PF_ATOMIC_LOAD(&r->stop)) {
        size_t batch = (size_t)r->pipeline;

        for (size_t i = 0; i < count; i++) {
            if (send_all(socks[i], r->batch, batch * r->requestLength))
                goto done;
        }
        for (size_t i = 0; i < count; i++) {
            if (receive(socks[i], buf, size, batch * response))
                goto done;
        }
        if (PF_ATOMIC_LOAD(&r->counting))
            c->requests += batch * count;
    }
    c->failed = 0;

done:
    while (opened)
        pf_socket_close(socks[--opened]);
    free(socks);
    free(buf);
    return 0;
}

static int dispatch_main(void *arg) {
    struct client *c = arg;
    struct pstrhttp_request req = { .url = "/hello" };
    struct pstrhttp_response res;

    while (!PF_ATOMIC_LOAD(&c->run->stop)) {
        for (int i = 0; i < 64; i++) {
            int rc = pstrhttp_dispatch(c->run->srv, &req, &res);
            if (rc || res.status != 200) {
                c->failed = 1;
                return 0;
            }
            pstrhttp_response_free(&res);
        }
        if (PF_ATOMIC_LOAD(&c->run->counting))
            c->requests += 64;
    }
    return 0;
}

/* Runs `count` threads for a while; requests per second, or -1. */
static double run_threads(
    const struct config *cfg, struct run *r, int (*fn)(void *), int count
) {
    struct client *clients = calloc((size_t)count, sizeof(*clients));
    uint64_t total = 0, start, time;
    int started = 0, failed = 0;

    if (!clients)
        return -1;
    PF_ATOMIC_STORE(&r->counting, 0);
    PF_ATOMIC_STORE(&r->stop, 0);
    for (; started < count; started++) {
        clients[started].run = r;
        if (pf_thrd_create(&clients[started].thread, fn, &clients[started])
            != pf_thrd_success) {
            failed = 1;
            break;
        }
    }

    pf_sleep_ns(200000000); /* Warm up */
    start = pf_time_ns();
    PF_ATOMIC_STORE(&r->counting, 1);
    if (!failed)
        pf_sleep_ns((uint64_t)(cfg->seconds * 1e9));
    PF_ATOMIC_STORE(&r->counting, 0);
    time = pf_time_ns() - start;
    PF_ATOMIC_STORE(&r->stop, 1);

    for (int i = 0; i < started; i++) {
        pf_thrd_join(clients[i].thread, NULL);
        total += clients[i].requests;
        failed |= clients[i].failed;
    }
    free(clients);
    return failed ? -1 : (double)total * 1e9 / (double)time;
}

static double run_scenario(
    const struct config *cfg, pstrhttp_t *srv, const struct scenario *s
) {
    size_t head = strlen(s->head), length = head + 64 + s->bodyLength;
    char *batch = malloc(length * (size_t)cfg->pipeline);
    struct run r;
    double rate;
    int n;

    if (!batch)
        return -1;
    n = s->bodyLength ? snprintf(
                            batch,
                            length,
                            "%sContent-Length: %d\r\n\r\n",
                            s->head,
                            (int)s->bodyLength
                        )
                      : snprintf(batch, length, "%s\r\n", s->head);
    memcpy(batch + n, filler, s->bodyLength);

    r.srv = srv;
    r.connections = cfg->connections;
    r.pipeline = cfg->pipeline;
    r.request = r.batch = batch;
    r.requestLength = (size_t)n + s->bodyLength;
    for (size_t i = 1; i < (size_t)cfg->pipeline; i++)
        memcpy(batch + i * r.requestLength, batch, r.requestLength);

    rate = run_threads(cfg, &r, client_main, cfg->clients);
    free(batch);
    return rate;
}

/* ------------------------------------------------------------------------ */
/* Program                                                                  */
/* ------------------------------------------------------------------------ */

static int failures;

static void report(
    const char *name, const char *how, int threads, double rate
) {
    if (rate < 0) {
        printf("%-12s %-12s %7d       failed\n", name, how, threads);
        failures++;
    } else {
        printf("%-12s %-12s %7d %12.0f\n", name, how, threads, rate);
    }
    fflush(stdout);
}

static bool wanted(const pf_argparser_t *args, const char *name) {
    for (int i = 0; i < args->paramc; i++) {
        if (strstr(name, args->paramv[i]))
            return true;
    }
    return args->paramc == 0;
}

static void bench(const struct config *cfg, const pf_argparser_t *args) {
    static const struct {
        enum pstrhttp_backend id;
        const char *name;
    } backends[] = {
        { PSTRHTTP_BACKEND_HTTP1, "http1" },
        { PSTRHTTP_BACKEND_MICROHTTPD, "microhttpd" },
    };
    int threads[3] = { 1, 2, 4 }, count = 3;

    if (cfg->ioThreads) {
        threads[0] = cfg->ioThreads;
        count = 1;
    }
    printf(
        "%-12s %-12s %7s %12s\n", "scenario", "backend", "threads", "requests/s"
    );

    for (size_t s = 0; s < sizeof(scenarios) / sizeof(*scenarios); s++) {
        if (!wanted(args, scenarios[s].name))
            continue;
        for (size_t b = 0; b < sizeof(backends) / sizeof(*backends); b++) {
            if (!pstrhttp_has_backend(backends[b].id))
                continue;
            for (int t = 0; t < count; t++) {
                pstrhttp_t *srv = server_open(cfg, backends[b].id, threads[t]);
                double rate = -1;

                if (srv && !pstrhttp_start(srv))
                    rate = run_scenario(cfg, srv, &scenarios[s]);
                report(scenarios[s].name, backends[b].name, threads[t], rate);
                pstrhttp_close(srv);
            }
        }
    }

    for (int t = 0; t < count && wanted(args, "dispatch"); t++) {
        pstrhttp_t *srv = server_open(cfg, PSTRHTTP_BACKEND_AUTO, 1);
        struct run r = { 0 };

        r.srv = srv;
        report(
            "dispatch",
            "-",
            threads[t],
            srv ? run_threads(cfg, &r, dispatch_main, threads[t]) : -1
        );
        pstrhttp_close(srv);
    }
}

static int on_arg(pf_argparser_t *p, void *user) {
    struct config *cfg = user;

    if (pf_option_help(p, NULL)
        || pf_option_int_range(p, "threads", 't', 1, 256, &cfg->ioThreads)
        || pf_option_int_range(p, "workers", 'w', 0, 256, &cfg->workers)
        || pf_option_int_range(p, "clients", 'c', 1, 256, &cfg->clients)
        || pf_option_int_range(
            p, "connections", 'n', 1, 1024, &cfg->connections
        )
        || pf_option_int_range(p, "pipeline", 'p', 1, 64, &cfg->pipeline)
        || pf_option_double(p, "time", 's', &cfg->seconds))
        return 0;
    return 0;
}

static void usage(pf_argparser_t *args) {
    fprintf(args->out, "usage: pstrhttp-bench [OPTION]... [SCENARIO]...\n\n");
    fprintf(
        args->out,
        "Runs the scenarios whose names contain a parameter, or all:\n "
    );
    for (size_t s = 0; s < sizeof(scenarios) / sizeof(*scenarios); s++)
        fprintf(args->out, " %s", scenarios[s].name);
    fprintf(
        args->out,
        " dispatch\n\n"
        "  -t, --threads N      I/O threads (1, 2 and 4)\n"
        "  -w, --workers N      worker threads (0)\n"
        "  -c, --clients N      client threads (4)\n"
        "  -n, --connections N  connections of each client thread (16)\n"
        "  -p, --pipeline N     requests sent at once per connection (1)\n"
        "  -s, --time SECONDS   length of each measurement (1)\n"
    );
    pf_argparser_help_options(args, PF_COMMON_HELP);
}

int main(int argc, char **argv) {
    struct config cfg = {
        .clients = 4, .connections = 16, .pipeline = 1, .seconds = 1
    };
    char dir[] = "pstrhttp-bench-XXXXXX", *data;
    pf_argparser_t args;
    int rc;

    if (pf_argparser_init(&args, argc, argv) < 0)
        return 1;
    args.err_prefix = "pstrhttp-bench: ";
    rc = pf_argparser_run(&args, on_arg, &cfg);
    if (rc < 0 || args.help) {
        if (args.help)
            usage(&args);
        pf_argparser_free(&args);
        return args.help ? 0 : 2;
    }

    memset(filler, 'x', sizeof(filler));
    data = malloc(FILE_SIZE);
    if (!data || !pf_mkdtemp(dir)) {
        fprintf(stderr, "pstrhttp-bench: can't make a temporary directory\n");
        free(data);
        pf_argparser_free(&args);
        return 1;
    }
    memset(data, 'x', FILE_SIZE);
    snprintf(file_path, sizeof(file_path), "%s/file", dir);
    if (pf_write_file(file_path, data, FILE_SIZE, 0))
        failures++;
    free(data);

    bench(&cfg, &args);

    pf_unlink(file_path);
    pf_rmdir(dir);
    pf_argparser_free(&args);
    return failures ? 1 : 0;
}
