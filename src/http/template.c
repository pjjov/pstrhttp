/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTML templates over pstring-template.

    A set holds the templates of one `pstrhttp_use_templates` call, sorted
    by name, in the server arena. It is read-only after initialization, like
    the tree, so rendering takes no locks. With `reload` a render compiles
    its own copies instead of changing the set. */

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/response.h"
#include "proto/syntax.h"

#include <cpolyfill/dirent.h>
#include <cpolyfill/errno.h>
#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/http/template.h>
#include <pstring/template.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The partial that a layout writes its page with. */
#define CONTENT "content"
#define EXTENSION ".html"
#define HTML_TYPE "text/html; charset=utf-8"

struct entry {
    pstring_t name;
    pstrtmpl_t *tmpl;
    const char *path; /* read again when rendered, NULL if it isn't */
};

struct set {
    const struct set *up; /* searched next */
    vec(struct entry) entries;
    pstrhttp_fn *fragment;
    bool strict;
};

/* Value of LAYOUT_KEY. `entry` is NULL if there is no layout. */
struct layout {
    const struct entry *entry;
};

PSTRHTTP_KEY(static, SET_KEY, "templates");
PSTRHTTP_KEY(static, LAYOUT_KEY, "template layout");
PSTRHTTP_KEY(static, ROUTE_KEY, "route template");
PSTRHTTP_KEY(static, VARS_KEY, "template vars");

/* Converts an error of pstring or cpolyfill to an errno code. */
static int to_errno(int rc) {
    return rc == PSTRING_EOBJECT ? EINVAL : rc < 0 ? pf_error_to_errno(rc) : rc;
}

/* ------------------------------------------------------------------------ */
/* Sets                                                                     */
/* ------------------------------------------------------------------------ */

static const struct entry *find(
    const struct set *set, const char *name, size_t length
) {
    pstring_t key = pstrhttp__slice(name, length);

    for (; set; set = set->up) {
        size_t low = 0, high = veclen(set->entries);

        while (low < high) {
            size_t mid = low + (high - low) / 2;
            const struct entry *e = vecptr(set->entries, mid);
            int order = pstrcmp(&key, &e->name);

            if (order == 0)
                return e;
            if (order < 0)
                high = mid;
            else
                low = mid + 1;
        }
    }
    return NULL;
}

/* A set being filled, for the callback of `pf_dir_walk`. */
struct loader {
    pstrhttp_node_t *node;
    const char *call;
    struct set *set;
    size_t dirLength;
    bool reload;
};

static int load_fail(
    struct loader *l, int error, const pstring_t *name, const char *why
) {
    char text[512];

    snprintf(
        text,
        sizeof(text),
        "template '%.*s': %s",
        (int)pstrlen(name),
        pstrbuf(name),
        why
    );
    return pstrhttp__fail_at(l->node, error, l->call, text);
}

static int add_entry(
    struct loader *l,
    const char *name,
    size_t nameLength,
    const pstring_t *source,
    const char *path
) {
    allocator_t *arena = pstrhttp__arena(l->node->srv);
    struct entry e = { .path = path };
    int rc;

    if (pstrhttp__copy(arena, &e.name, name, nameLength))
        return pstrhttp__fail_at(l->node, ENOMEM, l->call, "out of memory");
#ifdef _WIN32
    for (char *c = pstrbuf(&e.name); *c; c++) {
        if (*c == '\\')
            *c = '/';
    }
#endif

    if (nameLength == 0)
        return pstrhttp__fail_at(
            l->node, EINVAL, l->call, "a template has no name"
        );
    if (pstrhttp__same(name, nameLength, CONTENT))
        return load_fail(l, EINVAL, &e.name, "the name is reserved");

    e.tmpl = pstrtmpl_compile(source, arena);
    if (!e.tmpl)
        return load_fail(l, EINVAL, &e.name, pstrtmpl_last_error());

    rc = vecpush(l->set->entries, &e, 1);
    return rc ? pstrhttp__fail_at(l->node, ENOMEM, l->call, "out of memory")
              : 0;
}

/* Callback of `pf_dir_walk`. Failures are recorded in the server; any
   positive value above PF_WALK_SKIP stops the walk. */
#define WALK_FAILED 1000

static int add_file(
    const char *path, const struct pf_dirent *entry, int depth, void *user
) {
    struct loader *l = user;
    pstrhttp_t *srv = l->node->srv;
    size_t length = strlen(path), extension = strlen(EXTENSION);
    const char *name = path + l->dirLength;
    pstring_t source, copy = { 0 };
    pf_stat_t st;
    void *data;
    size_t size;
    int rc;
    (void)depth;

    if (entry->d_name[0] == '.')
        return PF_WALK_SKIP;
    if (length <= extension
        || strcmp(path + length - extension, EXTENSION) != 0)
        return 0;
    /* `x.html` can be a directory, or a symbolic link to a file. */
    if (pf_stat(path, &st) || st.type != PF_FILE_REGULAR)
        return 0;

    while (*name == '/' || *name == '\\')
        name++;

    rc = pf_read_file(path, &data, &size, srv->allocator);
    if (rc) {
        source = pstrhttp__slice(name, strlen(name));
        load_fail(l, to_errno(rc), &source, pf_strerror(rc));
        return WALK_FAILED;
    }

    rc = l->reload ? pstrhttp__strdup(srv, &copy, path, length) : 0;
    if (rc) {
        pstrhttp__fail_at(l->node, rc, l->call, "out of memory");
    } else {
        source = pstrhttp__slice(data, size);
        rc = add_entry(
            l,
            name,
            strlen(name) - extension,
            &source,
            l->reload ? pstrbuf(&copy) : NULL
        );
    }
    pf_read_file_free(data, size, srv->allocator);
    return rc ? WALK_FAILED : 0;
}

static int compare_entries(const void *a, const void *b) {
    return pstrcmp(
        &((const struct entry *)a)->name, &((const struct entry *)b)->name
    );
}

static int sort_entries(struct loader *l) {
    vec(struct entry) entries = l->set->entries;

    if (veclen(entries) < 2)
        return 0;

    qsort(
        vecptr(entries, 0),
        veclen(entries),
        sizeof(struct entry),
        compare_entries
    );
    for (size_t i = 1; i < veclen(entries); i++) {
        const struct entry *e = vecptr(entries, i);

        if (pstrcmp(&e[-1].name, &e->name) == 0)
            return load_fail(l, EEXIST, &e->name, "defined twice");
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Builders                                                                 */
/* ------------------------------------------------------------------------ */

/* Finds the template `name` from `node`, or records why there is none. */
static const struct entry *require(
    pstrhttp_node_t *node, const char *call, const char *name
) {
    const struct set *set = pstrhttp_lookup(node, &SET_KEY);
    const struct entry *e = find(set, name, strlen(name));
    struct loader l = { .node = node, .call = call };
    pstring_t text = pstrhttp__slice(name, strlen(name));

    if (!e)
        load_fail(
            &l, ENOENT, &text, set ? "not found" : "no templates were added"
        );
    return e;
}

static int set_layout(
    pstrhttp_node_t *node, const char *call, const char *name
) {
    struct layout *layout;
    const struct entry *e = NULL;

    if (name && !(e = require(node, call, name)))
        return node->srv->error;

    layout = zallocate(pstrhttp__arena(node->srv), sizeof(*layout));
    if (!layout)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    layout->entry = e;
    return pstrhttp_set(node, &LAYOUT_KEY, layout, NULL);
}

PSTR_API int pstrhttp_layout(pstrhttp_node_t *node, const char *name) {
    static const char call[] = "pstrhttp_layout";

    if (!pstrhttp__usable(node, call))
        return pstrhttp__sticky(node);
    return set_layout(node, call, name);
}

PSTR_API int pstrhttp_template(pstrhttp_node_t *route, const char *name) {
    static const char call[] = "pstrhttp_template";
    const struct entry *e;

    if (!pstrhttp__usable(route, call))
        return pstrhttp__sticky(route);
    if (!name)
        return pstrhttp__fail_at(route, EINVAL, call, "no name");
    if (!(e = require(route, call, name)))
        return route->srv->error;
    return pstrhttp_set(route, &ROUTE_KEY, (void *)e, NULL);
}

PSTR_API int pstrhttp_use_templates(
    pstrhttp_node_t *node, const struct pstrhttp_templates *options
) {
    static const char call[] = "pstrhttp_use_templates";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    struct loader l = { .node = node, .call = call };
    const struct set *up;
    int rc;

    if (!srv)
        return pstrhttp__sticky(node);
    if (!options || (!options->dir && !options->defs))
        return pstrhttp__fail_at(node, EINVAL, call, "no templates");

    l.set = zallocate(pstrhttp__arena(srv), sizeof(*l.set));
    if (l.set)
        l.set->entries = vecnew(struct entry, pstrhttp__arena(srv));
    if (!l.set || !l.set->entries)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");

    up = pstrhttp_lookup(node, &SET_KEY);
    l.set->up = up;
    l.set->fragment = options->fragment ? options->fragment
        : up                            ? up->fragment
                                        : NULL;
    l.set->strict = options->strict || (up && up->strict);

    for (const struct pstrhttp_template_def *d = options->defs; d && d->name;
         d++) {
        pstring_t source;

        if (!d->source)
            return pstrhttp__fail_at(
                node, EINVAL, call, "a template has no source"
            );
        source = pstrhttp__slice(d->source, strlen(d->source));
        if ((rc = add_entry(&l, d->name, strlen(d->name), &source, NULL)))
            return rc;
    }

    if (options->dir) {
        l.dirLength = strlen(options->dir);
        l.reload = options->reload != 0;
        rc = pf_dir_walk(options->dir, 0, PF_WALK_FOLLOW, add_file, &l);
        if (rc == WALK_FAILED)
            return srv->error;
        if (rc)
            return pstrhttp__fail_at(
                node, to_errno(rc), call, "can't read the directory"
            );
    }

    /* Pointers to entries are taken only after this. */
    if ((rc = sort_entries(&l))
        || (rc = pstrhttp_set(node, &SET_KEY, l.set, NULL)))
        return rc;
    return options->layout ? set_layout(node, call, options->layout) : 0;
}

/* ------------------------------------------------------------------------ */
/* Rendering                                                                */
/* ------------------------------------------------------------------------ */

/* A template compiled again for one render. */
struct reloaded {
    const struct entry *entry;
    pstrtmpl_t *tmpl;
    struct reloaded *next;
};

struct render {
    const struct set *set;
    const struct entry *content; /* the page while in a layout, or NULL */
    allocator_t *arena;
    struct reloaded *reloaded;
};

/* Returns the compiled template of `e`. Writes NULL on failure, and returns
   an error of pstring. */
static int compiled(
    struct render *r, const struct entry *e, const pstrtmpl_t **out
) {
    struct reloaded *it;
    pstring_t source;
    void *data;
    size_t size;
    int rc;

    *out = e->tmpl;
    if (!e->path)
        return 0;

    for (it = r->reloaded; it; it = it->next) {
        if (it->entry == e) {
            *out = it->tmpl;
            return 0;
        }
    }

    *out = NULL;
    it = allocate(r->arena, sizeof(*it));
    if (!it)
        return PSTRING_ENOMEM;
    /* A missing file isn't a missing partial, which could be ignored. */
    rc = pf_read_file(e->path, &data, &size, r->arena);
    if (rc)
        return rc == PF_ENOMEM ? PSTRING_ENOMEM : PSTRING_EIO;

    source = pstrhttp__slice(data, size);
    it->entry = e;
    it->tmpl = pstrtmpl_compile(&source, r->arena);
    if (!it->tmpl)
        return PSTRING_EINVAL;
    it->next = r->reloaded;
    r->reloaded = it;
    *out = it->tmpl;
    return 0;
}

static int partial(const pstrtmpl_t **out, const pstring_t *name, void *user) {
    struct render *r = user;
    const struct entry *e;

    if (pstrequals(name, CONTENT, sizeof(CONTENT) - 1) == PSTRING_TRUE)
        e = r->content;
    else
        e = find(r->set, pstrbuf(name), pstrlen(name));

    /* ENOENT would be ignored unless rendering is strict. */
    return e ? compiled(r, e, out) : PSTRING_EINVAL;
}

/* `pserde_save_obj`, but with everything in `arena`: that one takes the
   standard allocator for the items, whatever the one of `data`. */
static int save_fields(
    allocator_t *arena, pstrobj_t *data, pserde_fn fn, const void *value
) {
    pserde_t s;
    int rc = pserde_init_obj(&s, PSERDE_SAVE, data);

    if (rc)
        return rc;
    s.allocator = arena;
    rc = pserde_run(&s, fn, (void *)value);
    pserde_free(&s);
    return rc;
}

/* Makes the dict with the fields of `value`, then the `vars` it doesn't
   have. `vars` isn't changed, so nothing is left for the next render. */
static int make_data(
    allocator_t *arena,
    pserde_fn fn,
    const void *value,
    const pstrobj_t *vars,
    const pstrobj_t **out
) {
    pstrobj_t *data, *var;
    int rc;

    *out = vars;
    if (!fn)
        return 0;

    data = pstrobj_new(arena);
    if (!data)
        return PSTRING_ENOMEM;
    if ((rc = save_fields(arena, data, fn, value)))
        return rc;

    PSTROBJ_FOREACH(vars, var) {
        pstrobj_t *copy;

        if (pstrobj_dict_get(data, var->key))
            continue;
        copy = pstrobj_clone(var, arena);
        if (!copy)
            return PSTRING_ENOMEM;
        if ((rc = pstrobj_dict_insert(data, copy)))
            return rc;
    }
    *out = data;
    return 0;
}

/* Adds `page`, inside `layout` unless it's NULL, to `out`. Returns 0 or an
   errno code, with the reason in `why`. */
static int render(
    struct render *r,
    const struct entry *page,
    const struct entry *layout,
    pserde_fn fn,
    const void *value,
    const pstrobj_t *vars,
    pstring_t *out,
    const char **why
) {
    pstrtmpl_options_t options = {
        .partial = partial,
        .user = r,
        .strict = r->set->strict,
    };
    const pstrobj_t *data;
    const pstrtmpl_t *tmpl;
    int rc;

    rc = make_data(r->arena, fn, value, vars, &data);
    if (rc) {
        *why = pserde_last_error();
        if (!**why)
            *why = "can't save the values";
        return to_errno(rc);
    }

    r->content = layout ? page : NULL;
    rc = compiled(r, layout ? layout : page, &tmpl);
    if (rc) {
        *why = rc == PSTRING_EINVAL ? pstrtmpl_last_error()
                                    : "can't read the file";
        return to_errno(rc);
    }

    rc = pstrtmpl_render_buffer(tmpl, data, &options, out);
    *why = pstrtmpl_last_error();
    return to_errno(rc);
}

PSTR_API pstrobj_t *pstrhttp_template_vars(pstrhttp_ctx_t *ctx) {
    pstrobj_t *vars = pstrhttp_get(ctx, &VARS_KEY);

    if (vars || !ctx)
        return vars;

    vars = pstrobj_new(pstrhttp__ctx_arena(ctx));
    if (!vars || pstrobj_set_dict(vars)
        || pstrhttp_ctx_set(ctx, &VARS_KEY, vars))
        return NULL;
    return vars;
}

static bool has_type(pstrhttp_ctx_t *ctx) {
    VECFOREACH(ctx->resHeaders, h) {
        if (pstrhttp__casecmp(&h->name, "Content-Type", 12))
            return true;
    }
    return false;
}

/* Finds what a request asks for: `name`, or the template of the route. */
static const struct entry *entry_of(
    pstrhttp_ctx_t *ctx, const struct set *set, const char *name
) {
    const struct entry *e = name ? find(set, name, strlen(name))
                                 : pstrhttp_get(ctx, &ROUTE_KEY);

    if (!e)
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            name ? "no template '%s'" : "the route has no template%s",
            name ? name : ""
        );
    return e;
}

/* Renders `page` to the end of the response body. Returns 0 or an errno
   code. */
static int render_ctx(
    pstrhttp_ctx_t *ctx,
    const struct set *set,
    const struct entry *page,
    bool withLayout,
    pserde_fn fn,
    const void *value
) {
    struct render r = { .set = set, .arena = pstrhttp__ctx_arena(ctx) };
    const struct layout *layout = withLayout ? pstrhttp_get(ctx, &LAYOUT_KEY)
                                             : NULL;
    const struct entry *around = layout ? layout->entry : NULL;
    const char *why = "";
    int rc;

    if (ctx->noLayout)
        around = NULL;
    if (around && set->fragment) {
        rc = set->fragment(ctx);
        if (rc < 0)
            return -rc;
        if (rc > 0)
            around = NULL;
    }

    rc = render(
        &r,
        page,
        around,
        fn,
        value,
        pstrhttp_get(ctx, &VARS_KEY),
        &ctx->resBody,
        &why
    );
    if (rc)
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "rendering '%s': %s",
            pstrbuf(&page->name),
            why
        );
    return rc;
}

PSTR_API int pstrhttp_render(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *name,
    pserde_fn fn,
    const void *value
) {
    const struct set *set = pstrhttp_get(ctx, &SET_KEY);
    const struct entry *page;
    int rc;

    if (!ctx || status < 100 || status > 599)
        return -EINVAL;
    if (!(page = entry_of(ctx, set, name)))
        return -ENOENT;

    pstrhttp__body_reset(ctx);
    rc = render_ctx(ctx, set, page, true, fn, value);
    if (!rc && !has_type(ctx))
        rc = pstrhttp_set_header(ctx, "Content-Type", HTML_TYPE);
    if (rc)
        return -rc;

    pstrhttp_status(ctx, status);
    return PSTRHTTP_END;
}

PSTR_API int pstrhttp_render_add(
    pstrhttp_ctx_t *ctx, const char *name, pserde_fn fn, const void *value
) {
    const struct set *set = pstrhttp_get(ctx, &SET_KEY);
    const struct entry *page;
    int rc;

    if (!ctx)
        return -EINVAL;
    if (!(page = entry_of(ctx, set, name)))
        return -ENOENT;

    if (ctx->resFd >= 0 || ctx->streaming)
        pstrhttp__body_reset(ctx);
    rc = render_ctx(ctx, set, page, false, fn, value);
    if (!rc && !has_type(ctx))
        rc = pstrhttp_set_header(ctx, "Content-Type", HTML_TYPE);
    return rc ? -rc : PSTRHTTP_END;
}

PSTR_API int pstrhttp_template_buffer(
    const pstrhttp_node_t *node,
    const char *name,
    pserde_fn fn,
    const void *value,
    pstring_t *out
) {
    const struct entry *page;
    const char *why = "";
    arena_allocator_t arena;
    struct render r = { 0 };
    int rc;

    if (!node || !name || !out)
        return EINVAL;

    r.set = pstrhttp_lookup(node, &SET_KEY);
    page = find(r.set, name, strlen(name));
    if (!page)
        return ENOENT;

    arena_allocator_init(&arena, node->srv->allocator);
    r.arena = &arena.alloc;
    rc = render(&r, page, NULL, fn, value, NULL, out, &why);
    if (rc)
        pstrhttp__log(
            node->srv, PSTRHTTP_LOG_ERROR, "rendering '%s': %s", name, why
        );
    arena_allocator_free(&arena);
    return rc;
}

/* ------------------------------------------------------------------------ */
/* Hooks and callbacks                                                      */
/* ------------------------------------------------------------------------ */

struct failure {
    int status;
    pstring_t reason;
    pstring_t message;
};

static int failure_fields(pserde_t *s, void *value) {
    struct failure *f = value;

    return pserde_int(s, "status", &f->status)
        || pserde_pstring(s, "reason", &f->reason)
        || pserde_pstring(s, "message", &f->message);
}

PSTR_API int pstrhttp_template_errors(pstrhttp_ctx_t *ctx) {
    const struct set *set = pstrhttp_get(ctx, &SET_KEY);
    const pstring_t *message;
    const struct entry *page;
    const char *reason;
    struct failure f = { 0 };
    char name[32];

    f.status = pstrhttp_error(ctx, &message, NULL);
    if (!f.status)
        return PSTRHTTP_NEXT;

    snprintf(name, sizeof(name), "errors/%d", f.status);
    page = find(set, name, strlen(name));
    if (!page)
        page = find(set, "errors/error", 12);
    if (!page)
        return PSTRHTTP_NEXT;

    reason = pstrhttp__reason(f.status);
    f.reason = pstrhttp__slice(reason, strlen(reason));
    f.message = message ? *message : f.reason;

    /* What the handler set was for another body. */
    pstrhttp__body_reset(ctx);
    if (render_ctx(ctx, set, page, true, failure_fields, &f)
        || pstrhttp_set_header(ctx, "Content-Type", HTML_TYPE))
        return PSTRHTTP_NEXT; /* Leave it to the default rendering */

    pstrhttp_status(ctx, f.status);
    return PSTRHTTP_END;
}

#define HTMX_VARY                               \
    "HX-Request, HX-Request-Type, HX-Boosted, " \
    "HX-History-Restore-Request"

static bool header_is(pstrhttp_ctx_t *ctx, const char *name, const char *text) {
    const pstring_t *value = pstrhttp_header(ctx, name, 0);
    return value && pstrhttp__casecmp(value, text, strlen(text));
}

PSTR_API int pstrhttp_htmx_fragment(pstrhttp_ctx_t *ctx) {
    bool varies = false;
    int rc;

    if (!ctx)
        return -EINVAL;

    /* An error page can be the second one of an exchange. */
    VECFOREACH(ctx->resHeaders, h) {
        if (pstrhttp__casecmp(&h->name, "Vary", 4)
            && pstrhttp__casecmp(&h->value, HTMX_VARY, strlen(HTMX_VARY)))
            varies = true;
    }
    if (!varies && (rc = pstrhttp_add_header(ctx, "Vary", HTMX_VARY)))
        return -rc;

    if (!header_is(ctx, "HX-Request", "true")
        || header_is(ctx, "HX-History-Restore-Request", "true"))
        return 0;
    if (pstrhttp_header(ctx, "HX-Request-Type", 0))
        return !header_is(ctx, "HX-Request-Type", "full");
    return !header_is(ctx, "HX-Boosted", "true");
}
