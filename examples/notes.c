/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A JSON API: notes kept in memory, readable by anyone and changed with a
    token.

        ./notes [PORT] [TOKEN]
        curl http://127.0.0.1:8080/api/notes -H 'Authorization: Bearer secret' \
             -H 'Content-Type: application/json' -d '{"title": "Milk"}'
        curl http://127.0.0.1:8080/api/notes

    Shows a module mounted under a prefix, its state attached as a keyed
    value, a guard, JSON bodies and errors, and workers. */

#include <cpolyfill/signal.h>
#include <cpolyfill/threads.h>
#include <errno.h>
#include <pstring/http.h>
#include <pstring/http/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOTES_MAX 1000

struct note {
    int64_t id;
    pstring_t title;
    pstring_t text;
};

/* Handlers run on several workers, so the store has a lock. */
struct store {
    pf_mtx_t lock;
    const char *token;
    struct note notes[NOTES_MAX];
    size_t count;
    int64_t lastId;
};

PSTRHTTP_KEY(static, STORE, "notes store");

/* ---- JSON ---- */

/* One description loads, checks and saves a note. */
static int note_fields(pserde_t *s, void *value) {
    struct note *n = value;

    if (pserde_end(s)) {
        if (pserde_require(s, "title") && !pstrlen(&n->title))
            pserde_error(s, "title: must not be empty");
        return 0;
    }
    /* The server picks the ID; one in a request is an unknown key. */
    if (pserde_saving(s))
        pserde_int64(s, "id", &n->id);
    return pserde_pstring(s, "title", &n->title)
        || pserde_pstring(s, "text", &n->text);
}

static int note_item(pserde_t *s, size_t index, void *user) {
    struct store *store = user;
    return pserde_object(s, NULL, note_fields, &store->notes[index]);
}

static int store_fields(pserde_t *s, void *value) {
    struct store *store = value;
    return pserde_list(s, "notes", &store->count, note_item, store);
}

/* ---- Handlers ---- */

static struct note *find(struct store *store, pstrhttp_ctx_t *ctx) {
    int64_t id;

    if (pstrhttp_param_int(ctx, "id", &id))
        return NULL;
    for (size_t i = 0; i < store->count; i++) {
        if (store->notes[i].id == id)
            return &store->notes[i];
    }
    return NULL;
}

static int list_notes(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    int rc;

    /* The response is a copy, so the lock isn't held while it is sent. */
    pf_mtx_lock(&store->lock);
    rc = pstrhttp_json_send(ctx, 200, store_fields, store);
    pf_mtx_unlock(&store->lock);
    return rc;
}

static int get_note(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    struct note *n;
    int rc;

    pf_mtx_lock(&store->lock);
    n = find(store, ctx);
    rc = n ? pstrhttp_json_send(ctx, 200, note_fields, n)
           : pstrhttp_throw(ctx, 404, "No such note");
    pf_mtx_unlock(&store->lock);
    return rc;
}

static int add_note(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    struct note loaded = { 0 }, n = { 0 };
    char location[64];
    int rc = pstrhttp_json_body(ctx, note_fields, &loaded);

    if (rc != PSTRHTTP_NEXT)
        return rc; /* 400 or 415, with the reason */

    /* What was loaded ends with the exchange: keep copies. */
    if (pstrdup(&n.title, &loaded.title, NULL)
        || pstrdup(&n.text, &loaded.text, NULL)) {
        pstrfree(&n.title);
        return -ENOMEM;
    }

    pf_mtx_lock(&store->lock);
    if (store->count == NOTES_MAX) {
        pf_mtx_unlock(&store->lock);
        pstrfree(&n.title);
        pstrfree(&n.text);
        return pstrhttp_throw(ctx, 507, "Too many notes");
    }
    n.id = ++store->lastId;
    store->notes[store->count++] = n;
    rc = pstrhttp_json_send(ctx, 201, note_fields, &n);
    pf_mtx_unlock(&store->lock);

    snprintf(location, sizeof(location), "/api/notes/%lld", (long long)n.id);
    pstrhttp_set_header(ctx, "Location", location);
    return rc;
}

static int delete_note(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    struct note *n;

    pf_mtx_lock(&store->lock);
    n = find(store, ctx);
    if (n) {
        pstrfree(&n->title);
        pstrfree(&n->text);
        *n = store->notes[--store->count];
    }
    pf_mtx_unlock(&store->lock);

    if (!n)
        return pstrhttp_throw(ctx, 404, "No such note");
    pstrhttp_status(ctx, 204);
    return PSTRHTTP_END;
}

/* BEFORE hook: changing notes needs the token. */
static int guard(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    const pstring_t *token = pstrhttp_bearer(ctx);
    pstring_t wanted;

    pstrwrap(&wanted, (char *)store->token, 0, 0);
    if (pstrhttp_secure_equal(token, &wanted))
        return PSTRHTTP_NEXT;
    pstrhttp_set_header(ctx, "WWW-Authenticate", "Bearer");
    return pstrhttp_throw(ctx, 401, "A valid token is required");
}

/* ---- Tree ---- */

/* The module: needs a store, but not to know where it comes from. */
static int notes_module(pstrhttp_node_t *node, void *user) {
    pstrhttp_node_t *writes;
    (void)user;

    pstrhttp_require(node, &STORE);
    pstrhttp_route(node, PSTRHTTP_GET, "/", list_notes);
    pstrhttp_route(node, PSTRHTTP_GET, "/:id", get_note);

    writes = pstrhttp_group(node, NULL);
    pstrhttp_use(writes, PSTRHTTP_PHASE_BEFORE, guard);
    pstrhttp_body_limit(writes, 16 * 1024);
    pstrhttp_route(writes, PSTRHTTP_POST, "/", add_note);
    pstrhttp_route(writes, PSTRHTTP_DELETE, "/:id", delete_note);
    return 0;
}

static void store_free(void *value) {
    struct store *store = value;

    for (size_t i = 0; i < store->count; i++) {
        pstrfree(&store->notes[i].title);
        pstrfree(&store->notes[i].text);
    }
    pf_mtx_destroy(&store->lock);
    free(store);
}

static int init(pstrhttp_node_t *root, void *user) {
    struct store *store = calloc(1, sizeof(*store));

    if (!store || pf_mtx_init(&store->lock, pf_mtx_plain) != pf_thrd_success) {
        free(store);
        return ENOMEM;
    }
    store->token = user;

    pstrhttp_set(root, &STORE, store, store_free); /* The server's now */
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, pstrhttp_json_errors);
    pstrhttp_use_security_headers(root, "default-src 'none'");
    pstrhttp_use_rate_limit(root, 100, 1000);
    pstrhttp_mount(root, "/api/notes", notes_module, NULL);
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
    opt.workers = 4;
    opt.init = init;
    opt.user = argc > 2 ? argv[2] : "secret";
    opt.log = on_log;

    pf_shutdown_init(0);
    srv = pstrhttp_open(&opt);
    if (!srv || pstrhttp_start(srv)) {
        perror("notes");
        pstrhttp_close(srv);
        return 1;
    }
    printf("http://127.0.0.1:%d/api/notes\n", pstrhttp_port(srv));
    fflush(stdout);

    pf_shutdown_wait(NULL); /* Ctrl+C or SIGTERM */
    pstrhttp_stop(srv, 5000);
    pstrhttp_close(srv);
    pf_shutdown_done();
    return 0;
}
