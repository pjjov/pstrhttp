/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Private types shared by the core and the backends.

    Fields are added as milestones need them; see CLAUDE.md for the
    planned shape. Nothing here is part of the ABI.
*/

#ifndef PSTRHTTP_INTERNAL_H
#define PSTRHTTP_INTERNAL_H

#include <pstring/http.h>

#include <allocator.h>
#include <allocator_arena.h>
#include <iter/dict.h>
#include <iter/vec.h>
#include <stdbool.h>

struct pstrhttp__backend;
struct pstrhttp__rnode;

/** Default limit of buffered request bodies. */
#define PSTRHTTP__DEFAULT_MAX_BODY ((size_t)1 << 20)

/* libiter needs a plain type name for function pointers. */
typedef pstrhttp_fn *pstrhttp__hook;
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

/** A route as the router sees it, built once the tree is complete. */
struct pstrhttp__route {
    const pstrhttp_node_t *node; /** NULL for unmatched requests */
    pstring_t pattern;           /** Full path pattern, for messages */

    /* Hooks of the node and its ancestors: before root to leaf, after
       and error leaf to root. */
    vec(pstrhttp__hook) before;
    vec(pstrhttp__hook) after;
    vec(pstrhttp__hook) error;

    /** Values of the node and its ancestors, the nearest one winning. */
    dict(pstrhttp__key, void *) values;

    /** Names of the captured parameters, in path order. */
    vec(pstring_t) params;

    size_t bodyLimit;
};

/** Result of `pstrhttp__router_match`. */
struct pstrhttp__match {
    const struct pstrhttp__route *route; /** NULL if nothing matched */
    unsigned allowed; /** If no route: methods the path would accept */
    size_t paramCount;
};

/** Lifecycle of a server. */
enum pstrhttp__state {
    PSTRHTTP__INIT,    /** Inside `pstrhttp_open`: the tree may change */
    PSTRHTTP__READY,   /** Open, not serving */
    PSTRHTTP__RUNNING, /** Inside `run`, or after `start` */
    PSTRHTTP__STOPPED,
};

struct pstrhttp_t {
    struct pstrhttp_opt opt; /** Copy; strings still belong to the user */
    allocator_t *allocator;
    enum pstrhttp__state state;

    /** Holds the tree, the router and their strings until `close`. */
    arena_allocator_t arena;

    /** First builder error (sticky), 0 if none. */
    int error;

    pstrhttp_node_t root;
    pstrhttp_node_t dead;

    /** Every node except root and dead, in creation order. */
    vec(pstrhttp_node_t *) nodes;

    /* Router, built by `pstrhttp__compile`. */
    struct pstrhttp__rnode *router;
    struct pstrhttp__route unmatched; /** Root pipeline for 404 and 405 */
    size_t maxParams;

    const struct pstrhttp__backend *backend;
    void *backendData;
};

/** A request as parsed by a backend, handed to `pstrhttp__exchange_begin`.
    Strings only need to live until that call returns. */
struct pstrhttp__request {
    pstring_t method;
    pstring_t target; /** Raw request target */
    const pstring_t *headerNames;
    const pstring_t *headerValues;
    size_t headerCount;
    pstring_t remoteAddr;
    bool secure;
};

/* Allocation helpers on the server allocator. */
void *pstrhttp__alloc(pstrhttp_t *srv, size_t size);
void pstrhttp__free(pstrhttp_t *srv, void *ptr, size_t size);

/** Returns the arena of the server. */
static inline allocator_t *pstrhttp__arena(pstrhttp_t *srv) {
    return &srv->arena.alloc;
}

/** Copies `length` bytes into the server arena, NUL-terminated, and
    makes `out` a slice of the copy. Returns 0 or ENOMEM. */
int pstrhttp__strdup(
    pstrhttp_t *srv, pstring_t *out, const char *str, size_t length
);

/** Logs a formatted message to the server log sink, if any. */
void pstrhttp__log(pstrhttp_t *srv, int level, const char *format, ...);

/** Records a builder error once; later calls keep the first. Logs the
    message. Returns the sticky error. */
int pstrhttp__fail(pstrhttp_t *srv, int error, const char *format, ...);

/* Server construction without a backend, used by `pstrhttp_open` and by
   the tests: allocates the server and runs the initialization callback
   and `pstrhttp__compile`. Returns 0 or an errno code. */
int pstrhttp__build(const struct pstrhttp_opt *opt, pstrhttp_t **out);

/** Frees a server that has no backend state (or whose backend state was
    already destroyed), calling the value destructors. */
void pstrhttp__destroy(pstrhttp_t *srv);

/* Tree (tree.c) */

/** Initializes the root and dead nodes of a new server. */
void pstrhttp__tree_init(pstrhttp_t *srv);

/** Frees the containers of every node and calls value destructors. */
void pstrhttp__tree_free(pstrhttp_t *srv);

/** Writes the full path of `node` (its prefixes joined) to `out`, for
    messages. `out` is always NUL-terminated. */
void pstrhttp__node_path(const pstrhttp_node_t *node, char *out, size_t size);

/* Paths (path.c) */

/** One piece of a parsed path pattern. */
enum pstrhttp__segment_kind {
    PSTRHTTP__SEG_STATIC,
    PSTRHTTP__SEG_PARAM, /** `:name` */
    PSTRHTTP__SEG_REST,  /** `*name` */
};

/** Steps through the segments of a pattern or a normalized path.
    `*rest` is the input left to read, a slice. Returns 1 and sets `seg`
    (a slice of the input) for each segment, 0 at the end. */
int pstrhttp__next_segment(pstring_t *rest, pstring_t *seg);

/** Checks one pattern segment and returns its kind, setting `name` to
    the parameter name (or the segment for static ones). Returns -1 if
    the segment is invalid, with a reason in `*why`. */
int pstrhttp__segment_parse(
    const pstring_t *seg, pstring_t *name, const char **why
);

/** Checks a prefix or route path given to a builder. Returns 0, or
    EINVAL with a reason in `*why`. `allowRest` allows a final `*name`. */
int pstrhttp__pattern_check(
    const char *pattern, size_t length, bool allowRest, const char **why
);

/** Normalizes the path of a request target into `out`, which must hold
    `length + 1` bytes: drops the query, percent-decodes, removes empty
    and `.` segments, resolves `..` and drops the trailing slash. The
    result starts with `/`, is NUL-terminated, and its length goes to
    `*outLength`.
    Errors: EINVAL (not origin-form, bad escape, NUL, encoded `/`, `..`
    above the root). */
int pstrhttp__path_normalize(
    char *out, size_t *outLength, const char *target, size_t length
);

/* Router (router.c) */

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

#endif /* PSTRHTTP_INTERNAL_H */
