/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A to-do list with HTML templates and htmx.

    usage: todo [PORT]

    Handlers render the same templates for the whole page and for the parts
    that htmx replaces. Without JavaScript, adding still works: the browser
    posts the form and follows the redirect.
*/

#include <allocator.h>
#include <cpolyfill/signal.h>
#include <cpolyfill/threads.h>
#include <errno.h>
#include <pstring/http.h>
#include <pstring/http/template.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TODO_MAX 100
#define TITLE_MAX 200

struct todo {
    int64_t id;
    bool done;
    char title[TITLE_MAX];
};

struct store {
    pf_mtx_t lock; /* the server may use several threads */
    struct todo todos[TODO_MAX];
    size_t count;
    int64_t lastId;
};

PSTRHTTP_KEY(static, STORE, "todo store");
PSTRHTTP_KEY(static, TITLE, "form title");

/* ---- Templates ----

   Here they are part of the program. Set `dir` to load them from files, and
   `reload` to see changes without a restart. */

static const struct pstrhttp_template_def templates[] = {
    { "layout",
      "<!DOCTYPE html>\n"
      "<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
      "<title>To do</title>\n"
      "<script src=\"https://unpkg.com/htmx.org@2.0.11\"></script>\n"
      "</head><body>{{>content}}</body></html>\n" },
    { "list",
      "<h1>To do ({{>left}})</h1>\n"
      "<form method=\"post\" action=\"/\" enctype=\"multipart/form-data\"\n"
      "  hx-post=\"/\" hx-encoding=\"multipart/form-data\"\n"
      "  hx-target=\"#items\" hx-swap=\"beforeend\">\n"
      "<input name=\"title\" required><button>Add</button></form>\n"
      "<ul id=\"items\">{{#todos}}{{>item}}{{/todos}}</ul>\n" },
    { "item",
      "<li id=\"todo-{{id}}\">"
      "{{#done}}<s>{{title}}</s>{{/done}}{{^done}}{{title}}{{/done}}\n"
      "<button hx-post=\"/{{id}}/toggle\" hx-target=\"closest li\"\n"
      "  hx-swap=\"outerHTML\">Done</button>\n"
      "<button hx-delete=\"/{{id}}\" hx-target=\"closest li\"\n"
      "  hx-swap=\"outerHTML\">Delete</button></li>\n" },
    { "left", "<span id=\"left\">{{left}}</span>" },
    /* Replaces the element with the same ID, wherever it is. */
    { "left-oob", "<span id=\"left\" hx-swap-oob=\"true\">{{left}}</span>\n" },
    { "errors/error", "<p>{{status}} {{message}}</p>\n" },
    { 0 },
};

/* ---- Values ---- */

static int todo_fields(pserde_t *s, void *value) {
    struct todo *t = value;
    pstring_t title;

    pstrwrap(&title, t->title, 0, 0);
    return pserde_int64(s, "id", &t->id) || pserde_bool(s, "done", &t->done)
        || pserde_pstring(s, "title", &title);
}

static int todo_item(pserde_t *s, size_t index, void *user) {
    struct store *store = user;
    return pserde_object(s, NULL, todo_fields, &store->todos[index]);
}

static int left_fields(pserde_t *s, void *value) {
    struct store *store = value;
    int left = 0;

    for (size_t i = 0; i < store->count; i++)
        left += !store->todos[i].done;
    return pserde_int(s, "left", &left);
}

static int store_fields(pserde_t *s, void *value) {
    struct store *store = value;
    return left_fields(s, store)
        || pserde_list(s, "todos", &store->count, todo_item, store);
}

/* ---- Handlers ---- */

static struct todo *find(struct store *store, pstrhttp_ctx_t *ctx) {
    int64_t id;

    if (pstrhttp_param_int(ctx, "id", &id))
        return NULL;
    for (size_t i = 0; i < store->count; i++) {
        if (store->todos[i].id == id)
            return &store->todos[i];
    }
    return NULL;
}

static int list(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    int rc;

    pf_mtx_lock(&store->lock);
    rc = pstrhttp_render(ctx, 200, NULL, store_fields, store);
    pf_mtx_unlock(&store->lock);
    return rc;
}

/* Receives the form before `add` runs. */
static int form(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
) {
    char *title = pstrhttp_get(ctx, &TITLE);
    size_t used;

    if (!part || pstrequals(part->name, "title", 0) != PSTRING_TRUE)
        return 0;
    if (!title) {
        title = zallocate(pstrhttp_arena(ctx), TITLE_MAX);
        if (!title || pstrhttp_ctx_set(ctx, &TITLE, title))
            return ENOMEM;
    }
    used = strlen(title);
    if (length >= TITLE_MAX - used)
        return EMSGSIZE;
    memcpy(title + used, data, length);
    return 0;
}

static int add(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    const char *title = pstrhttp_get(ctx, &TITLE);
    struct todo *t;
    int rc;

    if (!title || !*title)
        return pstrhttp_throw(ctx, 422, "A title is required");

    pf_mtx_lock(&store->lock);
    if (store->count == TODO_MAX) {
        rc = pstrhttp_throw(ctx, 422, "The list is full");
    } else {
        t = &store->todos[store->count++];
        *t = (struct todo) { .id = ++store->lastId };
        snprintf(t->title, sizeof(t->title), "%s", title);

        if (!pstrhttp_header(ctx, "HX-Request", 0)) {
            rc = pstrhttp_redirect(ctx, 303, "/");
        } else {
            /* The new item, and the number in the heading. */
            rc = pstrhttp_render(ctx, 200, "item", todo_fields, t);
            if (rc >= 0)
                rc = pstrhttp_render_add(ctx, "left-oob", left_fields, store);
        }
    }
    pf_mtx_unlock(&store->lock);
    return rc;
}

static int toggle(pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    struct todo *t;
    int rc;

    pf_mtx_lock(&store->lock);
    if ((t = find(store, ctx))) {
        t->done = !t->done;
        rc = pstrhttp_render(ctx, 200, "item", todo_fields, t);
        if (rc >= 0)
            rc = pstrhttp_render_add(ctx, "left-oob", left_fields, store);
    } else {
        rc = pstrhttp_throw(ctx, 404, "No such item");
    }
    pf_mtx_unlock(&store->lock);
    return rc;
}

/* Answers with nothing for the item, which removes it. That needs a 200, as
   htmx ignores a 204. */
static int delete (pstrhttp_ctx_t *ctx) {
    struct store *store = pstrhttp_get(ctx, &STORE);
    struct todo *t;
    int rc;

    pf_mtx_lock(&store->lock);
    if ((t = find(store, ctx))) {
        size_t after = store->count - (size_t)(t - store->todos) - 1;

        memmove(t, t + 1, after * sizeof(*t));
        store->count--;
        rc = pstrhttp_render_add(ctx, "left-oob", left_fields, store);
    } else {
        rc = pstrhttp_throw(ctx, 404, "No such item");
    }
    pf_mtx_unlock(&store->lock);
    return rc;
}

/* BEFORE hook: other sites can't post here. Browsers send `Origin` with
   every request that isn't GET or HEAD. */
static int same_origin(pstrhttp_ctx_t *ctx) {
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    const pstring_t *host = pstrhttp_header(ctx, "Host", 0);

    if (!origin || pstrhttp_method(ctx) == PSTRHTTP_GET)
        return PSTRHTTP_NEXT;
    if (host && pstrlen(origin) == pstrlen(host) + 7
        && memcmp(pstrbuf(origin), "http://", 7) == 0
        && memcmp(pstrbuf(origin) + 7, pstrbuf(host), pstrlen(host)) == 0)
        return PSTRHTTP_NEXT;
    return pstrhttp_throw(ctx, 403, "Wrong origin");
}

/* ---- Tree ---- */

static void store_free(void *value) {
    struct store *store = value;

    pf_mtx_destroy(&store->lock);
    free(store);
}

static int init(pstrhttp_node_t *root, void *user) {
    struct store *store = calloc(1, sizeof(*store));
    struct pstrhttp_templates t = {
        .defs = templates,
        .layout = "layout",
        .fragment = pstrhttp_htmx_fragment,
    };
    pstrhttp_node_t *route;
    (void)user;

    if (!store || pf_mtx_init(&store->lock, pf_mtx_plain) != pf_thrd_success) {
        free(store);
        return ENOMEM;
    }

    pstrhttp_set(root, &STORE, store, store_free); /* The server's now */
    pstrhttp_use_templates(root, &t);
    pstrhttp_use(root, PSTRHTTP_PHASE_BEFORE, same_origin);
    pstrhttp_use(root, PSTRHTTP_PHASE_ERROR, pstrhttp_template_errors);

    route = pstrhttp_route(root, PSTRHTTP_GET, "/", list);
    pstrhttp_template(route, "list");
    route = pstrhttp_route(root, PSTRHTTP_POST, "/", add);
    pstrhttp_body_multipart(route, form, 4096);
    pstrhttp_route(root, PSTRHTTP_POST, "/:id/toggle", toggle);
    pstrhttp_route(root, PSTRHTTP_DELETE, "/:id", delete);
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
    opt.init = init;
    opt.log = on_log;

    pf_shutdown_init(0);
    srv = pstrhttp_open(&opt);
    if (!srv || pstrhttp_start(srv)) {
        perror("todo");
        pstrhttp_close(srv);
        return 1;
    }
    printf("http://127.0.0.1:%d/\n", pstrhttp_port(srv));
    fflush(stdout);

    pf_shutdown_wait(NULL); /* Ctrl+C or SIGTERM */
    pstrhttp_stop(srv, 5000);
    pstrhttp_close(srv);
    pf_shutdown_done();
    return 0;
}
