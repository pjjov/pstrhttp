/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The node tree: hooks, keyed values, nodes, and what builders share.
    It is built once during `pstrhttp_open` and read-only after. */

#ifndef PSTRHTTP_TREE_H
#define PSTRHTTP_TREE_H

#include <pstring/http.h>

#include <iter/vec.h>
#include <stdbool.h>
#include <stddef.h>

struct pstrhttp__route;

/** A hook and its data, which built-in middleware (ratelimit.c) reads
    from `ctx->hookData` while it runs; NULL for `pstrhttp_use`. */
typedef struct pstrhttp__hook {
    pstrhttp_fn *fn;
    void *data;
} pstrhttp__hook;

/* libiter needs a plain type name for pointers. */
typedef const pstrhttp_key_t *pstrhttp__key;

/** A value attached to a node with `pstrhttp_set`. */
typedef struct pstrhttp__value {
    pstrhttp__key key;
    void *value;
    pstrhttp_free_fn *free;
} pstrhttp__value;

/** Kinds of tree nodes. */
enum pstrhttp__node_kind {
    PSTRHTTP__NODE_DEAD, /** Returned by builders after an error */
    PSTRHTTP__NODE_ROOT,
    PSTRHTTP__NODE_GROUP,
    PSTRHTTP__NODE_ROUTE,
    PSTRHTTP__NODE_STATIC,
    PSTRHTTP__NODE_WS,
};

/** How a route receives its request body. */
enum pstrhttp__body {
    PSTRHTTP__BODY_BUFFER,
    PSTRHTTP__BODY_STREAM,
    PSTRHTTP__BODY_MULTIPART,
};

struct pstrhttp_node_t {
    pstrhttp_t *srv;
    pstrhttp_node_t *parent;
    enum pstrhttp__node_kind kind;

    pstring_t prefix; /** Path relative to the parent, a slice in the arena */
    pstring_t name;   /** Empty if unnamed, a slice in the arena */

    vec(pstrhttp__hook) hooks[3]; /** Indexed by `pstrhttp_phase` */
    vec(pstrhttp__value) values;
    vec(pstrhttp__key) required;

    /** Body limit for this node and its descendants, if `hasBodyLimit`. */
    bool hasBodyLimit;
    size_t bodyLimit;

    /* Routes, static file trees and WebSocket endpoints. */
    unsigned methods;
    pstrhttp_fn *handler;
    enum pstrhttp__body bodyMode;
    void (*bodyFn)(void); /** `pstrhttp_data_fn` or `pstrhttp_part_fn` */
    size_t bodyStreamLimit;
    pstring_t dir; /** Static: directory, a slice in the arena */
    unsigned fileFlags;
    const struct pstrhttp_ws_vt *ws;

    struct pstrhttp__route *compiled;
};

/** Initializes the root and dead nodes of a new server. */
void pstrhttp__tree_init(pstrhttp_t *srv);

/** Frees the containers of every node and calls value destructors. */
void pstrhttp__tree_free(pstrhttp_t *srv);

/** For builders outside tree.c: returns the server if `node` accepts
    builder calls (logging why not), else NULL; then return
    `pstrhttp__sticky(node)`. */
pstrhttp_t *pstrhttp__usable(pstrhttp_node_t *node, const char *call);
int pstrhttp__sticky(pstrhttp_node_t *node);

/** Records a builder error with the call and the node's path. */
int pstrhttp__fail_at(
    pstrhttp_node_t *node, int error, const char *call, const char *why
);

/** `pstrhttp_use` with hook data, logging errors as `call`. */
int pstrhttp__use(
    pstrhttp_node_t *node,
    enum pstrhttp_phase phase,
    pstrhttp_fn *hook,
    void *data,
    const char *call
);

/** Writes the full path of `node` (its prefixes joined) to `out`, for
    messages. `out` is always NUL-terminated. */
void pstrhttp__node_path(const pstrhttp_node_t *node, char *out, size_t size);

#endif /* PSTRHTTP_TREE_H */
