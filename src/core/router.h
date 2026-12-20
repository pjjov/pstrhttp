/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Compiled routes and matching. */

#ifndef PSTRHTTP_ROUTER_H
#define PSTRHTTP_ROUTER_H

#include "core/tree.h"

#include <iter/dict.h>

/** A node of the trie, see router.c. */
struct pstrhttp__rnode;

/** A hook of a route and the depth of its node (root = 0), so a failure or
    `PSTRHTTP_END` only runs ERROR and AFTER hooks of the nodes the request
    reached. */
typedef struct pstrhttp__step {
    pstrhttp__hook hook;
    size_t depth;
} pstrhttp__step;

/** A route as the router sees it, built once the tree is complete. */
struct pstrhttp__route {
    const pstrhttp_node_t *node; /** NULL for unmatched requests */
    pstring_t pattern;           /** Full path pattern, for messages */

    /* Hooks of the node and its ancestors: before root to leaf, after
       and error leaf to root. */
    vec(pstrhttp__step) before;
    vec(pstrhttp__step) after;
    vec(pstrhttp__step) error;

    /** Values of the node and its ancestors, the nearest one winning. */
    dict(pstrhttp__key, void *) values;

    /** Names of the captured parameters, in path order. */
    vec(pstring_t) params;

    size_t bodyLimit;
};

/** Returns the value of `key` for a route, or NULL. */
static inline void *pstrhttp__route_value(
    const struct pstrhttp__route *route, const pstrhttp_key_t *key
) {
    void **value = dictptr(route->values, &key);
    return value ? *value : NULL;
}

/** Result of `pstrhttp__router_match`. */
struct pstrhttp__match {
    const struct pstrhttp__route *route; /** NULL if nothing matched */
    unsigned allowed; /** If no route: methods the path would accept */
    size_t paramCount;
};

/** Builds routes and the router from the tree. Called once after the
    initialization callback. Errors are recorded with `pstrhttp__fail`. */
int pstrhttp__compile(pstrhttp_t *srv);

/** Finds the route for a method bit and a normalized path. `params` must
    hold `srv->maxParams` slices; it receives slices of `path`.
    Returns 0 with `out->route` set, or ENOENT: `out->allowed` is 0 for
    404 and the accepted methods for 405. HEAD falls back to GET. */
int pstrhttp__router_match(
    const pstrhttp_t *srv,
    unsigned method,
    const pstring_t *path,
    pstring_t *params,
    struct pstrhttp__match *out
);

#endif /* PSTRHTTP_ROUTER_H */
