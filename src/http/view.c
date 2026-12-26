/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Views: values that are rendered as HTML or JSON.

    The settings are a keyed value, so the nearest `pstrhttp_use_views` wins.
    With nested ones the hooks run for each, but the first AFTER hook takes the
    view, and the first ERROR hook that answers ends that stage. */

#include "core/ctx.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/accept.h"

#include <errno.h>
#include <pstring/http/json.h>
#include <pstring/http/view.h>
#include <string.h>

#ifdef PSTRHTTP_HAS_TEMPLATE
    #include <pstring/http/template.h>
#endif

struct views {
    const char *query; /** Or NULL */
    bool jsonOnly;
};

/* What the hooks of one exchange share, in its arena. */
struct state {
    enum pstrhttp_format format; /** 0 until it's known */
    const char *name;
    pserde_fn fn; /** NULL if there is no view */
    const void *value;
};

PSTRHTTP_KEY(static, VIEWS_KEY, "views");
PSTRHTTP_KEY(static, STATE_KEY, "view");

/* Returns NULL without memory. */
static struct state *state_of(pstrhttp_ctx_t *ctx) {
    struct state *s = pstrhttp_get(ctx, &STATE_KEY);

    if (s)
        return s;
    s = zallocate(pstrhttp__ctx_arena(ctx), sizeof(*s));
    return s && !pstrhttp_ctx_set(ctx, &STATE_KEY, s) ? s : NULL;
}

/* ---- Format ---- */

/* What `Accept` says about one media type. */
struct match {
    int quality;
    int specificity; /** 0 not mentioned, 1 any, 2 any of the type, 3 exact */
};

/* The most specific range counts, whatever the order. */
static void apply(struct match *m, int specificity, int quality) {
    if (specificity > m->specificity)
        *m = (struct match) { quality, specificity };
}

static bool prefers_json(pstrhttp_ctx_t *ctx) {
    struct match html = { 0 }, json = { 0 };
    const pstring_t *h;

    for (size_t i = 0; (h = pstrhttp_header(ctx, "Accept", i)); i++) {
        const char *in = pstrbuf(h), *end = in + pstrlen(h);
        struct pstrhttp__accept a;

        while (pstrhttp__next_accept(&in, end, &a)) {
            if (pstrhttp__casecmp(&a.name, "text/html", 9)) {
                apply(&html, 3, a.quality);
            } else if (pstrhttp__casecmp(&a.name, "text/*", 6)) {
                apply(&html, 2, a.quality);
            } else if (pstrhttp__casecmp(&a.name, "application/json", 16)) {
                apply(&json, 3, a.quality);
            } else if (pstrhttp__casecmp(&a.name, "application/*", 13)) {
                apply(&json, 2, a.quality);
            } else if (pstrhttp__casecmp(&a.name, "*/*", 3)) {
                apply(&html, 1, a.quality);
                apply(&json, 1, a.quality);
            }
        }
    }

    if (json.quality != html.quality)
        return json.quality > html.quality;
    return json.quality && json.specificity > html.specificity;
}

/* The query parameter that chooses the format, or NULL. */
static const pstring_t *asked(pstrhttp_ctx_t *ctx, const struct views *v) {
    return v && v->query ? pstrhttp_query(ctx, v->query, 0) : NULL;
}

/* Returns 0 for one that doesn't exist. */
static enum pstrhttp_format parse(const pstring_t *text) {
    if (pstrequals(text, "html", 4) == PSTRING_TRUE)
        return PSTRHTTP_FORMAT_HTML;
    if (pstrequals(text, "fragment", 8) == PSTRING_TRUE)
        return PSTRHTTP_FORMAT_FRAGMENT;
    if (pstrequals(text, "json", 4) == PSTRING_TRUE)
        return PSTRHTTP_FORMAT_JSON;
    return 0;
}

static bool json_only(const struct views *v) {
#ifdef PSTRHTTP_HAS_TEMPLATE
    return v && v->jsonOnly;
#else
    (void)v;
    return true;
#endif
}

PSTR_API enum pstrhttp_format pstrhttp_format(pstrhttp_ctx_t *ctx) {
    const struct views *v = pstrhttp_get(ctx, &VIEWS_KEY);
    const pstring_t *text;
    enum pstrhttp_format format = 0;
    struct state *s;

    if (!ctx || json_only(v))
        return PSTRHTTP_FORMAT_JSON;
    s = state_of(ctx);
    if (s && s->format)
        return s->format;

    text = asked(ctx, v);
    if (text)
        format = parse(text);
    if (!format) {
        format = prefers_json(ctx) ? PSTRHTTP_FORMAT_JSON
                                   : PSTRHTTP_FORMAT_HTML;
        if (s)
            pstrhttp_add_header(ctx, "Vary", "Accept");
    }
    if (s)
        s->format = format;
    return format;
}

/* ---- Hooks ---- */

/* BEFORE hook: refuses a format that doesn't exist. */
static int check_query(pstrhttp_ctx_t *ctx) {
    const struct views *v = pstrhttp_get(ctx, &VIEWS_KEY);
    const pstring_t *text = asked(ctx, v);

    if (!text)
        return PSTRHTTP_NEXT;
    if (json_only(v) && parse(text) != PSTRHTTP_FORMAT_JSON)
        return pstrhttp_throw(ctx, 400, "Only JSON is available");
    if (!parse(text))
        return pstrhttp_throw(
            ctx, 400, "Unknown format, use html, fragment or json"
        );
    return PSTRHTTP_NEXT;
}

/* AFTER hook. */
static int render_view(pstrhttp_ctx_t *ctx) {
    struct state *s = pstrhttp_get(ctx, &STATE_KEY);
    enum pstrhttp_format format;
    pserde_fn fn;
    int rc;

    /* After a failure the response is its error page. */
    if (!s || !s->fn || pstrhttp_error(ctx, NULL, NULL))
        return PSTRHTTP_NEXT;
    fn = s->fn;
    s->fn = NULL;

    format = pstrhttp_format(ctx);
#ifdef PSTRHTTP_HAS_TEMPLATE
    if (format != PSTRHTTP_FORMAT_JSON) {
        ctx->noLayout = format == PSTRHTTP_FORMAT_FRAGMENT;
        rc = pstrhttp_render(ctx, ctx->status, s->name, fn, s->value);
        return rc < 0 ? rc : PSTRHTTP_NEXT;
    }
#endif
    (void)format;
    rc = pstrhttp_json_send(ctx, ctx->status, fn, s->value);
    return rc < 0 ? rc : PSTRHTTP_NEXT;
}

/* ERROR hook. */
static int render_error(pstrhttp_ctx_t *ctx) {
    enum pstrhttp_format format = pstrhttp_format(ctx);

#ifdef PSTRHTTP_HAS_TEMPLATE
    if (format != PSTRHTTP_FORMAT_JSON) {
        ctx->noLayout = format == PSTRHTTP_FORMAT_FRAGMENT;
        return pstrhttp_template_errors(ctx);
    }
#endif
    (void)format;
    return pstrhttp_json_errors(ctx);
}

/* ---- API ---- */

PSTR_API int pstrhttp_view(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *name,
    pserde_fn fn,
    const void *value
) {
    struct state *s;

    if (!ctx || !fn || status < 200 || status > 599)
        return -EINVAL;
    if (!pstrhttp_get(ctx, &VIEWS_KEY)) {
        pstrhttp_log(
            ctx, PSTRHTTP_LOG_ERROR, "pstrhttp_view without pstrhttp_use_views"
        );
        return -EINVAL;
    }
    if (!(s = state_of(ctx)))
        return -ENOMEM;

    s->name = name;
    s->fn = fn;
    s->value = value;
    pstrhttp_status(ctx, status);
    return PSTRHTTP_END;
}

PSTR_API int pstrhttp_use_views(
    pstrhttp_node_t *node, const struct pstrhttp_views *options
) {
    static const char call[] = "pstrhttp_use_views";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    pstring_t query = { 0 };
    struct views *v;
    int rc;

    if (!srv)
        return pstrhttp__sticky(node);

    v = zallocate(pstrhttp__arena(srv), sizeof(*v));
    if (!v)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    if (options && options->query) {
        size_t length = strlen(options->query);

        if (!length)
            return pstrhttp__fail_at(node, EINVAL, call, "empty query name");
        if (pstrhttp__strdup(srv, &query, options->query, length))
            return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
        v->query = pstrbuf(&query);
    }
    v->jsonOnly = options && options->jsonOnly;

    if ((rc = pstrhttp_set(node, &VIEWS_KEY, v, NULL))
        || (rc = pstrhttp__use(
                node, PSTRHTTP_PHASE_BEFORE, check_query, NULL, call
            ))
        || (rc = pstrhttp__use(
                node, PSTRHTTP_PHASE_AFTER, render_view, NULL, call
            )))
        return rc;
    return pstrhttp__use(node, PSTRHTTP_PHASE_ERROR, render_error, NULL, call);
}
