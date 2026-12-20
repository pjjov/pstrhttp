/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Cross-origin resource sharing.

    The settings are a keyed value, so the nearest `pstrhttp_use_cors`
    wins and its hook runs once per request (`ctx->corsDone`).

    Preflights (OPTIONS with `Origin` and `Access-Control-Request-Method`)
    rarely have a route of their own. When no route takes OPTIONS,
    exchange begin finds the route the preflight asks about
    (`pstrhttp__cors_find`) and the root pipeline answers it with that
    route's settings instead of 405, so the guards of its groups don't
    see a request that carries no credentials. A route that does take
    OPTIONS gets the preflight answered by the hook.
*/

#include "core/ctx.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/request.h"
#include "http/response.h"
#include "middleware/middleware.h"
#include "proto/syntax.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

PSTRHTTP_KEY(static, CORS_KEY, "cors");

struct pstrhttp__cors {
    pstring_t *origins;
    size_t originCount;
    bool anyOrigin;
    bool credentials;
    unsigned methods;
    const char *headers;       /** Or NULL */
    const char *exposeHeaders; /** Or NULL */
    unsigned maxAge;
};

static const struct pstrhttp__cors *cors_of(const struct pstrhttp__route *r) {
    return pstrhttp__route_value(r, &CORS_KEY);
}

static bool is_preflight(pstrhttp_ctx_t *ctx) {
    return ctx->method == PSTRHTTP_OPTIONS && pstrhttp_header(ctx, "Origin", 0)
        && pstrhttp_header(ctx, "Access-Control-Request-Method", 0);
}

static bool origin_allowed(
    const struct pstrhttp__cors *c, const pstring_t *origin
) {
    if (c->anyOrigin)
        return true;
    for (size_t i = 0; i < c->originCount; i++) {
        if (pstrhttp__casecmp(
                origin, pstrbuf(&c->origins[i]), pstrlen(&c->origins[i])
            ))
            return true;
    }
    return false;
}

static int add(pstrhttp_ctx_t *ctx, const char *name, const char *value) {
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

/* Headers shared by preflights and actual requests. Returns 0, or an
   errno code. */
static int allow_origin(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__cors *c, const pstring_t *origin
) {
    int rc;

    if (c->anyOrigin)
        return add(ctx, "Access-Control-Allow-Origin", "*");

    rc = pstrhttp__add_header(
        ctx, "Access-Control-Allow-Origin", 27, pstrbuf(origin), pstrlen(origin)
    );
    if (!rc && c->credentials)
        rc = add(ctx, "Access-Control-Allow-Credentials", "true");
    return rc;
}

/* Answers a preflight: 204, with the CORS headers if the origin may. */
static int preflight(
    pstrhttp_ctx_t *ctx, const struct pstrhttp__cors *c, unsigned allowed
) {
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    char methods[128];
    int rc;

    rc = add(
        ctx,
        "Vary",
        "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"
    );
    if (!rc && origin_allowed(c, origin)) {
        pstrhttp__method_list(
            c->methods ? c->methods : allowed, methods, sizeof(methods)
        );
        rc = allow_origin(ctx, c, origin);
        if (!rc)
            rc = add(ctx, "Access-Control-Allow-Methods", methods);
        if (!rc && c->headers)
            rc = add(ctx, "Access-Control-Allow-Headers", c->headers);
        if (!rc && c->maxAge) {
            char age[16];

            snprintf(age, sizeof(age), "%u", c->maxAge);
            rc = add(ctx, "Access-Control-Max-Age", age);
        }
    }
    if (rc)
        return -rc;

    pstrhttp__body_reset(ctx);
    ctx->status = 204;
    return PSTRHTTP_END;
}

void pstrhttp__cors_find(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    const pstring_t *asked;
    struct pstrhttp__match m;
    unsigned method;

    if (!is_preflight(ctx) || !ctx->allowed)
        return;

    /* The asked method, or any the path takes: an unknown method still
       gets the list to refuse it with. */
    asked = pstrhttp_header(ctx, "Access-Control-Request-Method", 0);
    method = pstrhttp__method_bit(asked) & ctx->allowed;
    if (!method)
        method = ctx->allowed & (~ctx->allowed + 1);

    if (pstrhttp__router_match(srv, method, &ctx->path, ctx->params, &m) == 0)
        ctx->preflight = cors_of(m.route);
}

int pstrhttp__cors_preflight(pstrhttp_ctx_t *ctx) {
    return preflight(ctx, ctx->preflight, ctx->allowed);
}

/* Methods of every route at the request path. */
static int path_methods(pstrhttp_ctx_t *ctx, unsigned *out) {
    pstrhttp_t *srv = ctx->srv;
    struct pstrhttp__match m;
    pstring_t *params = NULL;

    if (srv->maxParams) {
        params = allocate(
            pstrhttp__ctx_arena(ctx), srv->maxParams * sizeof(*params)
        );
        if (!params)
            return ENOMEM;
    }
    pstrhttp__router_match(srv, 0, &ctx->path, params, &m);
    *out = m.allowed;
    return 0;
}

/* BEFORE hook. */
static int cors(pstrhttp_ctx_t *ctx) {
    const struct pstrhttp__cors *c = cors_of(ctx->route);
    const pstring_t *origin = pstrhttp_header(ctx, "Origin", 0);
    unsigned allowed;
    int rc;

    if (ctx->corsDone || !c || !origin)
        return PSTRHTTP_NEXT;
    ctx->corsDone = true;

    if (is_preflight(ctx)) {
        /* Without a route the root pipeline answers it, or it is 404. */
        if (!ctx->route->node)
            return PSTRHTTP_NEXT;
        rc = path_methods(ctx, &allowed);
        return rc ? -rc : preflight(ctx, c, allowed);
    }

    rc = c->anyOrigin ? 0 : add(ctx, "Vary", "Origin");
    if (!rc && origin_allowed(c, origin)) {
        rc = allow_origin(ctx, c, origin);
        if (!rc && c->exposeHeaders)
            rc = add(ctx, "Access-Control-Expose-Headers", c->exposeHeaders);
    }
    return rc ? -rc : PSTRHTTP_NEXT;
}

/* Copies an optional header value into the server arena. */
static int copy_value(
    pstrhttp_node_t *node, const char *call, const char *in, const char **out
) {
    pstring_t copy;
    size_t length;

    *out = NULL;
    if (!in)
        return 0;

    length = strlen(in);
    if (length == 0 || !pstrhttp__is_value(in, length))
        return pstrhttp__fail_at(node, EINVAL, call, "invalid header value");
    if (pstrhttp__strdup(node->srv, &copy, in, length))
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    *out = pstrbuf(&copy);
    return 0;
}

static int copy_origins(
    pstrhttp_node_t *node,
    const char *call,
    const char *const *origins,
    struct pstrhttp__cors *c
) {
    pstrhttp_t *srv = node->srv;
    size_t count = 0;

    while (origins[count])
        count++;
    c->origins = allocate(pstrhttp__arena(srv), count * sizeof(pstring_t));
    if (!c->origins)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");

    for (size_t i = 0; i < count; i++) {
        const char *o = origins[i];
        size_t length = strlen(o);

        if (length == 0 || !pstrhttp__is_value(o, length))
            return pstrhttp__fail_at(node, EINVAL, call, "invalid origin");
        if (strcmp(o, "*") == 0)
            c->anyOrigin = true;
        else if (
            pstrhttp__strdup(srv, &c->origins[c->originCount++], o, length)
        )
            return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }
    return 0;
}

PSTR_API int pstrhttp_use_cors(
    pstrhttp_node_t *node, const struct pstrhttp_cors *options
) {
    static const char call[] = "pstrhttp_use_cors";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    struct pstrhttp__cors *c;
    int rc;

    if (!srv)
        return pstrhttp__sticky(node);
    if (!options || !options->origins || !options->origins[0])
        return pstrhttp__fail_at(node, EINVAL, call, "no origins");

    c = zallocate(pstrhttp__arena(srv), sizeof(*c));
    if (!c)
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    if ((rc = copy_origins(node, call, options->origins, c)))
        return rc;

    c->credentials = options->credentials != 0;
    if (c->anyOrigin && c->credentials)
        return pstrhttp__fail_at(
            node, EINVAL, call, "credentials can't be allowed for \"*\""
        );

    c->methods = options->methods;
    c->maxAge = options->maxAge;
    if ((rc = copy_value(node, call, options->headers, &c->headers))
        || (rc = copy_value(
                node, call, options->exposeHeaders, &c->exposeHeaders
            )))
        return rc;

    rc = pstrhttp_set(node, &CORS_KEY, c, NULL);
    if (rc)
        return rc;
    return pstrhttp__use(node, PSTRHTTP_PHASE_BEFORE, cors, NULL, call);
}
