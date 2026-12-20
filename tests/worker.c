/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Worker pool, through `pstrhttp_dispatch`: steps run on workers, the
    body and the response stay on the dispatching thread, and suspension
    works from both sides of the handoff. */

#include "tests.h"

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"

#include <cpolyfill/atomic.h>
#include <cpolyfill/threads.h>
#include <stdio.h>
#include <string.h>

static pstrhttp_t *build_workers(pstrhttp_init_fn *init, unsigned workers) {
    struct pstrhttp_opt opt = { .init = init, .workers = workers };
    pstrhttp_t *srv = NULL;

    return pstrhttp__build(&opt, &srv) ? NULL : srv;
}

/* The dispatching thread, set by each test before its requests. */
static pf_thrd_t caller;

static const pstrhttp_key_t thread_key = { "thread" };

/* BEFORE: records whether hooks run away from the caller. */
static int where(pstrhttp_ctx_t *ctx) {
    static int elsewhere = 1, here = 0;
    bool away = !pf_thrd_equal(pf_thrd_current(), caller);

    pstrhttp_ctx_set(ctx, &thread_key, away ? &elsewhere : &here);
    return PSTRHTTP_NEXT;
}

static int report(pstrhttp_ctx_t *ctx) {
    const int *away = pstrhttp_get(ctx, &thread_key);
    bool handler = !pf_thrd_equal(pf_thrd_current(), caller);
    char text[32];
    int n;

    n = snprintf(text, sizeof(text), "%d%d", *away, handler);
    return pstrhttp_send(ctx, 200, NULL, text, (size_t)n);
}

static int echo(pstrhttp_ctx_t *ctx) {
    const pstring_t *body = pstrhttp_body(ctx);
    return pstrhttp_send(ctx, 200, NULL, pstrbuf(body), pstrlen(body));
}

/* Suspends and resumes before returning: the resume wins the race
   against parking. */
static int instant(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    pstrhttp_resume(ctx, pstrhttp_send(ctx, 201, NULL, "instant", 7));
    return rc;
}

/* Suspends; a resumer thread finishes it. */
static PF_ATOMIC(pstrhttp_ctx_t *) parked;

static int later(pstrhttp_ctx_t *ctx) {
    int rc = pstrhttp_suspend(ctx);
    PF_ATOMIC_STORE(&parked, ctx);
    return rc;
}

static int stamp(pstrhttp_ctx_t *ctx) {
    pstrhttp_set_header(ctx, "X-After", "yes");
    return PSTRHTTP_NEXT;
}

static int failing(pstrhttp_ctx_t *ctx) {
    return pstrhttp_throw(ctx, 418, "teapot");
}

static int init_app(pstrhttp_node_t *root, void *user) {
    (void)user;

    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, where);
    pstrhttp_use(root, PSTRHTTP_PHASE_AFTER, stamp);
    pstrhttp_route(root, PSTRHTTP_GET, "/report", report);
    pstrhttp_route(root, PSTRHTTP_POST, "/echo", echo);
    pstrhttp_route(root, PSTRHTTP_GET, "/instant", instant);
    pstrhttp_route(root, PSTRHTTP_GET, "/later", later);
    pstrhttp_route(root, PSTRHTTP_GET, "/fail", failing);
    return 0;
}

static int test_runs_on_workers(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    caller = pf_thrd_current();

    /* Without workers everything runs on the caller. */
    srv = build_workers(init_app, 0);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/report", NULL, &res), 0);
    PF_ASSERT_ALWAYS(test_body_is(&res, "00"));
    pstrhttp_response_free(&res);
    test_free(srv);

    srv = build_workers(init_app, 2);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/report", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 200);
    PF_ASSERT_ALWAYS(test_body_is(&res, "11"));
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-After"), "yes");
    pstrhttp_response_free(&res);

    /* The body is fed between the BEFORE hooks and the handler. */
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "POST", "/echo", "data", &res), 0);
    PF_ASSERT_ALWAYS(test_body_is(&res, "data"));
    pstrhttp_response_free(&res);

    /* Errors, and requests without a route (no user code but hooks). */
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/fail", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 418);
    PF_ASSERT_ALWAYS(test_body_is(&res, "teapot"));
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-After"), "yes");
    pstrhttp_response_free(&res);
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/nope", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 404);
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

static int test_suspend_on_worker(int seed, int i) {
    struct pstrhttp_response res;
    pstrhttp_t *srv;
    (void)seed, (void)i;

    caller = pf_thrd_current();
    srv = build_workers(init_app, 1);
    PF_ASSERT_ALWAYS_NOT_NULL(srv);

    /* Resumed during the step: the worker carries on in place. */
    PF_ASSERT_ALWAYS_EQ(test_request(srv, "GET", "/instant", NULL, &res), 0);
    PF_ASSERT_ALWAYS_EQ(res.status, 201);
    PF_ASSERT_ALWAYS(test_body_is(&res, "instant"));
    PF_ASSERT_ALWAYS_STR_EQ(test_header(&res, "X-After"), "yes");
    pstrhttp_response_free(&res);

    test_free(srv);
    return PF_TEST_PASS;
}

/* Load: several dispatching threads, some exchanges resumed by another
   thread. Mostly for TSan. */

#define CLIENTS 4
#define ROUNDS 200

struct load {
    pstrhttp_t *srv;
    PF_ATOMIC(int) failures;
    PF_ATOMIC(int) running;
};

struct client {
    struct load *l;
    int id;
};

static int resumer(void *arg) {
    struct load *l = arg;

    while (PF_ATOMIC_LOAD(&l->running)) {
        pstrhttp_ctx_t *ctx = PF_ATOMIC_EXCHANGE(&parked, NULL);

        if (ctx)
            pstrhttp_resume(ctx, pstrhttp_send(ctx, 202, NULL, "later", 5));
        else
            pf_thrd_yield();
    }
    return 0;
}

static int client_main(void *arg) {
    struct client *c = arg;
    struct load *l = c->l;

    for (int k = 0; k < ROUNDS; k++) {
        struct pstrhttp_response res;
        int expect = 200;
        const char *url = "/report";

        /* One suspension in flight at a time: `parked` has one slot. */
        if (k % 50 == 0 && c->id == 0) {
            url = "/later";
            expect = 202;
        } else if (k % 3 == 1) {
            url = "/instant";
            expect = 201;
        }

        if (test_request(l->srv, "GET", url, NULL, &res)
            || res.status != expect)
            PF_ATOMIC_FETCH_ADD(&l->failures, 1);
        pstrhttp_response_free(&res);
    }
    return 0;
}

static int test_load(int seed, int i) {
    struct load l = { 0 };
    struct client args[CLIENTS];
    pf_thrd_t clients[CLIENTS], res;
    (void)seed, (void)i;

    caller = pf_thrd_current();
    l.srv = build_workers(init_app, 3);
    PF_ASSERT_ALWAYS_NOT_NULL(l.srv);
    PF_ATOMIC_STORE(&l.running, 1);

    PF_ASSERT_ALWAYS_EQ(pf_thrd_create(&res, resumer, &l), pf_thrd_success);
    for (int k = 0; k < CLIENTS; k++) {
        args[k] = (struct client) { &l, k };
        PF_ASSERT_ALWAYS_EQ(
            pf_thrd_create(&clients[k], client_main, &args[k]), pf_thrd_success
        );
    }
    for (int k = 0; k < CLIENTS; k++)
        pf_thrd_join(clients[k], NULL);

    PF_ATOMIC_STORE(&l.running, 0);
    pf_thrd_join(res, NULL);
    PF_ASSERT_ALWAYS_EQ(PF_ATOMIC_LOAD(&l.failures), 0);
    test_free(l.srv);
    return PF_TEST_PASS;
}

const pf_test_t worker_tests[] = {
    { test_runs_on_workers, "runs_on_workers" },
    { test_suspend_on_worker, "suspend_on_worker" },
    { test_load, "load" },
    { 0 },
};
