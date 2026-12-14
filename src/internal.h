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
#include <stdbool.h>

struct pstrhttp__backend;

/** Kinds of tree nodes. */
enum pstrhttp__node_kind {
    PSTRHTTP__NODE_ROOT,
    PSTRHTTP__NODE_GROUP,
    PSTRHTTP__NODE_ROUTE,
    PSTRHTTP__NODE_STATIC,
    PSTRHTTP__NODE_WS,
};

struct pstrhttp_node_t {
    pstrhttp_t *srv;
    pstrhttp_node_t *parent;
    enum pstrhttp__node_kind kind;
    pstring_t prefix; /** Path relative to the parent, as given */
    pstring_t name;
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

    /** First builder error (sticky), 0 if none. */
    int error;

    pstrhttp_node_t root;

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

/** Logs a formatted message to the server log sink, if any. */
void pstrhttp__log(pstrhttp_t *srv, int level, const char *format, ...);

/** Records a builder error once; later calls keep the first. Logs the
    message. Returns `error` for convenient `return` statements. */
int pstrhttp__fail(pstrhttp_t *srv, int error, const char *format, ...);

#endif /* PSTRHTTP_INTERNAL_H */
