/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Route compilation and matching.

    The router is a trie of path segments. Each trie node has sorted
    static children, at most one `:param` child, the endpoints of routes
    that end there and the endpoints of `*rest` routes that capture what
    follows. Matching prefers static over `:param` over `*rest` and
    backtracks, so its recursion depth is bounded by the route patterns,
    never by the request.
*/

#include "internal.h"

#include <errno.h>
#include <iter/hash.h>
#include <string.h>

struct endpoint {
    unsigned methods;
    struct pstrhttp__route *route;
};

struct child {
    pstring_t segment;
    struct pstrhttp__rnode *node;
};

struct pstrhttp__rnode {
    vec(struct child) statics;
    struct pstrhttp__rnode *param;
    vec(struct endpoint) here; /** Routes ending at this node */
    vec(struct endpoint) rest; /** `*rest` routes starting after it */
};

#define MESSAGE_PATH 256

/* ------------------------------------------------------------------------ */
/* Compilation                                                              */
/* ------------------------------------------------------------------------ */

static struct pstrhttp__rnode *rnode_new(pstrhttp_t *srv) {
    allocator_t *arena = pstrhttp__arena(srv);
    struct pstrhttp__rnode *n = zallocate(arena, sizeof(*n));

    if (!n)
        return NULL;

    n->statics = vecnew(struct child, arena);
    n->here = vecnew(struct endpoint, arena);
    n->rest = vecnew(struct endpoint, arena);
    return n->statics && n->here && n->rest ? n : NULL;
}

/* Collects `node` and its ancestors, root first. */
static const pstrhttp_node_t **chain_of(
    pstrhttp_t *srv, const pstrhttp_node_t *node, size_t *depth
) {
    const pstrhttp_node_t **chain;
    size_t n = 0;

    for (const pstrhttp_node_t *it = node; it; it = it->parent)
        n++;

    chain = allocate(pstrhttp__arena(srv), n * sizeof(*chain));
    if (!chain)
        return NULL;

    *depth = n;
    for (const pstrhttp_node_t *it = node; it; it = it->parent)
        chain[--n] = it;
    return chain;
}

static int append_hooks(
    vec(pstrhttp__hook) dst,
    vec(size_t) depths,
    vec(pstrhttp__hook) src,
    size_t depth
) {
    if (!src)
        return 0;

    for (size_t i = 0; i < veclen(src); i++) {
        if (vecpush1(depths, depth))
            return ENOMEM;
    }
    return vecappend(dst, src) ? ENOMEM : 0;
}

static int flatten(
    pstrhttp_t *srv,
    struct pstrhttp__route *route,
    const pstrhttp_node_t **chain,
    size_t depth
) {
    allocator_t *arena = pstrhttp__arena(srv);

    route->before = vecnew(pstrhttp__hook, arena);
    route->after = vecnew(pstrhttp__hook, arena);
    route->error = vecnew(pstrhttp__hook, arena);
    route->values = dictnew(
        pstrhttp__key, void *, iter_hash_ptr, iter_eq_ptr, arena
    );
    route->params = vecnew(pstring_t, arena);
    route->beforeDepth = vecnew(size_t, arena);
    route->afterDepth = vecnew(size_t, arena);
    route->errorDepth = vecnew(size_t, arena);
    if (!route->before || !route->after || !route->error || !route->values
        || !route->params || !route->beforeDepth || !route->afterDepth
        || !route->errorDepth)
        return ENOMEM;

    route->bodyLimit = srv->opt.limits.maxBody ? srv->opt.limits.maxBody
                                               : PSTRHTTP__DEFAULT_MAX_BODY;

    for (size_t i = 0; i < depth; i++) {
        const pstrhttp_node_t *n = chain[i];

        if (n->hasBodyLimit)
            route->bodyLimit = n->bodyLimit;

        if (append_hooks(
                route->before,
                route->beforeDepth,
                n->hooks[PSTRHTTP_PHASE_BEFORE],
                i
            ))
            return ENOMEM;

        if (n->values) {
            VECFOREACH(n->values, it) {
                if (dictset(route->values, &it->key, &it->value))
                    return ENOMEM;
            }
        }
    }

    /* AFTER and ERROR run from the leaf up; hooks of one node keep the
       order they were added in. */
    for (size_t i = depth; i-- > 0;) {
        const pstrhttp_node_t *n = chain[i];

        if (append_hooks(
                route->after,
                route->afterDepth,
                n->hooks[PSTRHTTP_PHASE_AFTER],
                i
            )
            || append_hooks(
                route->error,
                route->errorDepth,
                n->hooks[PSTRHTTP_PHASE_ERROR],
                i
            ))
            return ENOMEM;
    }

    return 0;
}

static int check_required(
    pstrhttp_t *srv,
    const struct pstrhttp__route *route,
    const pstrhttp_node_t **chain,
    size_t depth
) {
    for (size_t i = 0; i < depth; i++) {
        if (!chain[i]->required)
            continue;

        VECFOREACH(chain[i]->required, key) {
            if (!dictptr(route->values, key)) {
                const char *name = (*key)->name ? (*key)->name : "(unnamed)";
                return pstrhttp__fail(
                    srv,
                    EINVAL,
                    "route %s requires the value \"%s\", which isn't set on "
                    "it or its ancestors",
                    pstrbuf(&route->pattern),
                    name
                );
            }
        }
    }

    return 0;
}

static struct pstrhttp__rnode *static_child(
    pstrhttp_t *srv, struct pstrhttp__rnode *n, const pstring_t *seg
) {
    struct child c = { 0 };

    VECFOREACH(n->statics, it) {
        if (pstrequal(&it->segment, seg) == PSTRING_TRUE)
            return it->node;
    }

    c.segment = *seg;
    c.node = rnode_new(srv);
    if (!c.node || vecpush(n->statics, &c, 1))
        return NULL;
    return c.node;
}

static int add_endpoint(
    pstrhttp_t *srv,
    vec(struct endpoint) list,
    struct pstrhttp__route *route,
    unsigned methods
) {
    struct endpoint e = { methods, route };

    VECFOREACH(list, it) {
        if (it->methods & methods) {
            return pstrhttp__fail(
                srv,
                EINVAL,
                "route %s conflicts with route %s",
                pstrbuf(&route->pattern),
                pstrbuf(&it->route->pattern)
            );
        }
    }

    return vecpush(list, &e, 1) ? ENOMEM : 0;
}

/* Walks the prefixes of the chain, adding parameter names to the route
   and creating trie nodes. */
static int insert(
    pstrhttp_t *srv,
    struct pstrhttp__route *route,
    const pstrhttp_node_t **chain,
    size_t depth
) {
    const pstrhttp_node_t *leaf = chain[depth - 1];
    struct pstrhttp__rnode *n = srv->router;
    pstring_t restName = { 0 };
    bool isRest = false;

    for (size_t i = 0; i < depth; i++) {
        pstring_t rest = chain[i]->prefix, seg, name;

        while (pstrhttp__next_segment(&rest, &seg)) {
            const char *why = NULL;
            int kind = pstrhttp__segment_parse(&seg, &name, &why);

            if (kind < 0) /* Checked by the builders already. */
                return pstrhttp__fail(
                    srv, EINVAL, "route %s: %s", pstrbuf(&route->pattern), why
                );

            if (kind != PSTRHTTP__SEG_STATIC) {
                VECFOREACH(route->params, it) {
                    if (pstrequal(it, &name) == PSTRING_TRUE)
                        return pstrhttp__fail(
                            srv,
                            EINVAL,
                            "route %s uses the parameter \"%.*s\" twice",
                            pstrbuf(&route->pattern),
                            (int)pstrlen(&name),
                            pstrbuf(&name)
                        );
                }
                if (vecpush(route->params, &name, 1))
                    return ENOMEM;
            }

            if (kind == PSTRHTTP__SEG_STATIC)
                n = static_child(srv, n, &seg);
            else if (kind == PSTRHTTP__SEG_PARAM)
                n = n->param ? n->param : (n->param = rnode_new(srv));
            else
                isRest = true, restName = name;

            if (!n)
                return ENOMEM;
        }
    }

    /* Static file trees capture the rest of the path as "path". */
    if (leaf->kind == PSTRHTTP__NODE_STATIC) {
        pstrwrapb(&restName, (char *)"path", 4, 4);
        if (vecpush(route->params, &restName, 1))
            return ENOMEM;
        isRest = true;
    }

    return add_endpoint(srv, isRest ? n->rest : n->here, route, leaf->methods);
}

static int build_route(
    pstrhttp_t *srv, struct pstrhttp__route *route, pstrhttp_node_t *node
) {
    char path[MESSAGE_PATH];
    const pstrhttp_node_t **chain;
    size_t depth = 0;
    int rc;

    pstrhttp__node_path(node, path, sizeof(path));
    if (node->kind == PSTRHTTP__NODE_STATIC)
        strncat(
            path, path[1] ? "/*path" : "*path", sizeof(path) - strlen(path) - 1
        );
    if (pstrhttp__strdup(srv, &route->pattern, path, strlen(path)))
        return ENOMEM;

    chain = chain_of(srv, node, &depth);
    if (!chain)
        return ENOMEM;

    route->node = node;
    if ((rc = flatten(srv, route, chain, depth)))
        return rc;
    if ((rc = check_required(srv, route, chain, depth)))
        return rc;

    if (node->kind != PSTRHTTP__NODE_ROOT) {
        if ((rc = insert(srv, route, chain, depth)))
            return rc;
        if (veclen(route->params) > srv->maxParams)
            srv->maxParams = veclen(route->params);
    }

    return 0;
}

static int compare_child(const void *a, const void *b) {
    return pstrcmp(
        &((const struct child *)a)->segment, &((const struct child *)b)->segment
    );
}

static void sort_trie(struct pstrhttp__rnode *n) {
    vecsort(n->statics, compare_child);
    VECFOREACH(n->statics, it) { sort_trie(it->node); }
    if (n->param)
        sort_trie(n->param);
}

int pstrhttp__compile(pstrhttp_t *srv) {
    int rc;

    if (srv->error)
        return srv->error;

    srv->router = rnode_new(srv);
    if (!srv->router)
        return pstrhttp__fail(srv, ENOMEM, "out of memory");

    /* Unmatched requests run the root's hooks only. */
    rc = build_route(srv, &srv->unmatched, &srv->root);
    srv->unmatched.node = NULL;
    if (rc)
        return rc == ENOMEM ? pstrhttp__fail(srv, rc, "out of memory") : rc;

    VECFOREACH(srv->nodes, it) {
        pstrhttp_node_t *node = *it;

        if (node->kind != PSTRHTTP__NODE_ROUTE
            && node->kind != PSTRHTTP__NODE_STATIC
            && node->kind != PSTRHTTP__NODE_WS)
            continue;
        if (node->kind == PSTRHTTP__NODE_WS)
            srv->hasWs = true;

        node->compiled = zallocate(
            pstrhttp__arena(srv), sizeof(*node->compiled)
        );
        rc = node->compiled ? build_route(srv, node->compiled, node) : ENOMEM;
        if (rc == ENOMEM)
            return pstrhttp__fail(srv, rc, "out of memory");
        if (rc)
            return rc;
    }

    sort_trie(srv->router);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Matching                                                                 */
/* ------------------------------------------------------------------------ */

static const struct pstrhttp__rnode *find_static(
    const struct pstrhttp__rnode *n, const pstring_t *seg
) {
    size_t lo = 0, hi = veclen(n->statics);

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const struct child *c = vecptr(n->statics, mid);
        int cmp = pstrcmp(&c->segment, seg);

        if (cmp == 0)
            return c->node;
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }

    return NULL;
}

static const struct pstrhttp__route *pick(
    vec(struct endpoint) list, unsigned method, unsigned *allowed
) {
    VECFOREACH(list, it) {
        if (it->methods & method)
            return it->route;
        *allowed |= it->methods;
    }
    return NULL;
}

/* `rest` is what is left of the path; `end` is the end of the whole
   path, for `*rest` captures. */
static const struct pstrhttp__route *match(
    const struct pstrhttp__rnode *n,
    pstring_t rest,
    const char *end,
    unsigned method,
    pstring_t *params,
    size_t count,
    struct pstrhttp__match *out
) {
    const struct pstrhttp__route *route;
    const struct pstrhttp__rnode *next;
    pstring_t seg;

    if (!pstrhttp__next_segment(&rest, &seg)) {
        if ((route = pick(n->here, method, &out->allowed))) {
            out->paramCount = count;
            return route;
        }
        if ((route = pick(n->rest, method, &out->allowed))) {
            pstrwrapb(&params[count], (char *)end, 0, 0);
            out->paramCount = count + 1;
            return route;
        }
        return NULL;
    }

    if ((next = find_static(n, &seg))) {
        route = match(next, rest, end, method, params, count, out);
        if (route)
            return route;
    }

    if (n->param) {
        params[count] = seg;
        route = match(n->param, rest, end, method, params, count + 1, out);
        if (route)
            return route;
    }

    if ((route = pick(n->rest, method, &out->allowed))) {
        size_t len = (size_t)(end - pstrbuf(&seg));
        pstrwrapb(&params[count], pstrbuf(&seg), len, len);
        out->paramCount = count + 1;
        return route;
    }

    return NULL;
}

int pstrhttp__router_match(
    const pstrhttp_t *srv,
    unsigned method,
    const pstring_t *path,
    pstring_t *params,
    struct pstrhttp__match *out
) {
    const char *end = pstrbuf(path) + pstrlen(path);

    memset(out, 0, sizeof(*out));
    if (!srv->router)
        return ENOENT;

    out->route = match(srv->router, *path, end, method, params, 0, out);
    if (!out->route && method == PSTRHTTP_HEAD)
        out->route = match(
            srv->router, *path, end, PSTRHTTP_GET, params, 0, out
        );

    if (out->route) {
        out->allowed = 0;
        return 0;
    }

    out->paramCount = 0;
    if (out->allowed & PSTRHTTP_GET)
        out->allowed |= PSTRHTTP_HEAD;
    return ENOENT;
}
