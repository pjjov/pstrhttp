/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Building the node tree. Every builder records its first failure in
    the server and returns the dead node, which every builder accepts and
    ignores, so users don't need to check return values. */

#include "core/tree.h"
#include "core/path.h"
#include "core/server.h"

#include <errno.h>
#include <pstring/transform.h>
#include <string.h>

void pstrhttp__tree_init(pstrhttp_t *srv) {
    srv->root.srv = srv;
    srv->root.kind = PSTRHTTP__NODE_ROOT;
    srv->dead.srv = srv;
    srv->dead.kind = PSTRHTTP__NODE_DEAD;
}

static void free_values(pstrhttp_node_t *node) {
    if (!node->values)
        return;

    VECFOREACH_REV(node->values, it) {
        if (it->free)
            it->free(it->value);
    }
}

void pstrhttp__tree_free(pstrhttp_t *srv) {
    /* Children before parents, the reverse of creation. Containers live
       in the arena and go with it. */
    if (srv->nodes) {
        VECFOREACH_REV(srv->nodes, it) { free_values(*it); }
    }
    free_values(&srv->root);
}

void pstrhttp__node_path(const pstrhttp_node_t *node, char *out, size_t size) {
    const pstrhttp_node_t *chain[64];
    size_t depth = 0, w = 0;

    if (size == 0)
        return;

    for (; node && depth < 64; node = node->parent)
        chain[depth++] = node;

    while (depth-- > 0) {
        const pstring_t *prefix = &chain[depth]->prefix;
        const char *buf = pstrbuf(prefix);
        size_t len = pstrlen(prefix);

        while (len > 0 && buf[0] == '/')
            buf++, len--;
        while (len > 0 && buf[len - 1] == '/')
            len--;
        if (len == 0)
            continue;

        if (w + 1 < size)
            out[w++] = '/';
        for (size_t i = 0; i < len && w + 1 < size; i++)
            out[w++] = buf[i];
    }

    if (w == 0 && size > 1)
        out[w++] = '/';
    out[w] = '\0';
}

PSTR_API int pstrhttp_node_path(const pstrhttp_node_t *node, pstring_t *out) {
    const pstrhttp_node_t *it;
    size_t depth = 0, start;

    if (!node || !out)
        return EINVAL;

    start = pstrlen(out);
    for (it = node; it; it = it->parent)
        depth++;

    /* From the root down. Trees are shallow, so it just walks up again. */
    while (depth-- > 0) {
        const char *buf;
        size_t len;

        it = node;
        for (size_t i = 0; i < depth; i++)
            it = it->parent;

        buf = pstrbuf(&it->prefix);
        len = pstrlen(&it->prefix);
        while (len > 0 && buf[0] == '/')
            buf++, len--;
        while (len > 0 && buf[len - 1] == '/')
            len--;
        if (len && (pstrcatc(out, '/') || pstrcats(out, buf, len)))
            return ENOMEM;
    }

    return pstrlen(out) == start && pstrcatc(out, '/') ? ENOMEM : 0;
}

/* ------------------------------------------------------------------------ */
/* Builder helpers                                                          */
/* ------------------------------------------------------------------------ */

#define PATH_MAX_MSG 256

/* Returns the server if `node` accepts builder calls. Calls after an
   error are ignored silently; calls after initialization are logged but
   don't change the server, which is already open. */
pstrhttp_t *pstrhttp__usable(pstrhttp_node_t *node, const char *fn) {
    pstrhttp_t *srv;

    if (!node)
        return NULL;

    srv = node->srv;
    if (srv->state != PSTRHTTP__INIT) {
        pstrhttp__log(
            srv,
            PSTRHTTP_LOG_ERROR,
            "%s: the tree can only change during initialization",
            fn
        );
        return NULL;
    }

    if (srv->error || node->kind == PSTRHTTP__NODE_DEAD)
        return NULL;

    return srv;
}

/* Result of a builder call that was ignored. */
int pstrhttp__sticky(pstrhttp_node_t *node) {
    return node && node->srv->error ? node->srv->error : EINVAL;
}

/* Records a builder error with the call and the node's path. */
int pstrhttp__fail_at(
    pstrhttp_node_t *node, int error, const char *fn, const char *why
) {
    char path[PATH_MAX_MSG];

    pstrhttp__node_path(node, path, sizeof(path));
    return pstrhttp__fail(node->srv, error, "%s at %s: %s", fn, path, why);
}

static int lazy_vecs(pstrhttp_node_t *node) {
    allocator_t *arena = pstrhttp__arena(node->srv);

    for (int i = 0; i < 3; i++) {
        if (!node->hooks[i]
            && !(node->hooks[i] = vecnew(pstrhttp__hook, arena)))
            return ENOMEM;
    }
    if (!node->values && !(node->values = vecnew(pstrhttp__value, arena)))
        return ENOMEM;
    if (!node->required && !(node->required = vecnew(pstrhttp__key, arena)))
        return ENOMEM;
    return 0;
}

/* Creates a child of a root or group. Returns the dead node on failure. */
static pstrhttp_node_t *new_node(
    pstrhttp_node_t *parent,
    enum pstrhttp__node_kind kind,
    const char *prefix,
    bool allowRest,
    const char *fn
) {
    pstrhttp_t *srv = parent->srv;
    size_t length = prefix ? strlen(prefix) : 0;
    const char *why = NULL;
    pstrhttp_node_t *node;

    if (parent->kind != PSTRHTTP__NODE_ROOT
        && parent->kind != PSTRHTTP__NODE_GROUP) {
        pstrhttp__fail_at(
            parent, EINVAL, fn, "only the root and groups have children"
        );
        return &srv->dead;
    }

    if (pstrhttp__pattern_check(
            prefix ? prefix : "", length, allowRest, &why
        )) {
        pstrhttp__fail_at(parent, EINVAL, fn, why);
        return &srv->dead;
    }

    node = zallocate(pstrhttp__arena(srv), sizeof(*node));
    if (!node || pstrhttp__strdup(srv, &node->prefix, prefix, length)
        || vecpush(srv->nodes, &node, 1)) {
        pstrhttp__fail_at(parent, ENOMEM, fn, "out of memory");
        return &srv->dead;
    }

    node->srv = srv;
    node->parent = parent;
    node->kind = kind;
    return node;
}

/* ------------------------------------------------------------------------ */
/* Structure                                                                */
/* ------------------------------------------------------------------------ */

PSTR_API pstrhttp_node_t *pstrhttp_group(
    pstrhttp_node_t *parent, const char *prefix
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_group");

    if (!srv)
        return parent ? &parent->srv->dead : NULL;

    return new_node(
        parent, PSTRHTTP__NODE_GROUP, prefix, false, "pstrhttp_group"
    );
}

PSTR_API pstrhttp_node_t *pstrhttp_mount(
    pstrhttp_node_t *parent,
    const char *prefix,
    pstrhttp_init_fn *init,
    void *user
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_mount");
    pstrhttp_node_t *group;
    int rc;

    if (!srv)
        return parent ? &parent->srv->dead : NULL;

    if (!init) {
        pstrhttp__fail_at(parent, EINVAL, "pstrhttp_mount", "no init callback");
        return &srv->dead;
    }

    group = new_node(
        parent, PSTRHTTP__NODE_GROUP, prefix, false, "pstrhttp_mount"
    );
    if (group->kind == PSTRHTTP__NODE_DEAD)
        return group;

    rc = init(group, user);
    if (rc > 0)
        pstrhttp__fail_at(group, rc, "pstrhttp_mount", strerror(rc));
    else if (rc < 0)
        pstrhttp__fail_at(
            group,
            EINVAL,
            "pstrhttp_mount",
            "init callback returned a negative value, expected 0 or a "
            "positive errno code"
        );

    return srv->error ? &srv->dead : group;
}

PSTR_API pstrhttp_node_t *pstrhttp_route(
    pstrhttp_node_t *parent,
    unsigned methods,
    const char *path,
    pstrhttp_fn *handler
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_route");
    pstrhttp_node_t *node;

    if (!srv)
        return parent ? &parent->srv->dead : NULL;

    if (!handler) {
        pstrhttp__fail_at(parent, EINVAL, "pstrhttp_route", "no handler");
        return &srv->dead;
    }
    if ((methods & PSTRHTTP_ANY) == 0 || (methods & ~(unsigned)PSTRHTTP_ANY)) {
        pstrhttp__fail_at(
            parent, EINVAL, "pstrhttp_route", "invalid method mask"
        );
        return &srv->dead;
    }

    node = new_node(parent, PSTRHTTP__NODE_ROUTE, path, true, "pstrhttp_route");
    if (node->kind != PSTRHTTP__NODE_DEAD) {
        node->methods = methods;
        node->handler = handler;
    }
    return node;
}

PSTR_API int pstrhttp_routes(
    pstrhttp_node_t *parent, const struct pstrhttp_route_def *defs
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_routes");

    if (!srv)
        return pstrhttp__sticky(parent);

    if (!defs)
        return pstrhttp__fail_at(parent, EINVAL, "pstrhttp_routes", "no table");

    for (; defs->path || defs->handler || defs->methods; defs++) {
        pstrhttp_node_t *node;

        node = pstrhttp_route(parent, defs->methods, defs->path, defs->handler);
        if (defs->name)
            pstrhttp_name(node, defs->name);
    }

    return srv->error;
}

PSTR_API int pstrhttp_name(pstrhttp_node_t *node, const char *name) {
    pstrhttp_t *srv = pstrhttp__usable(node, "pstrhttp_name");

    if (!srv)
        return pstrhttp__sticky(node);

    if (!name)
        return pstrhttp__fail_at(node, EINVAL, "pstrhttp_name", "no name");

    if (pstrhttp__strdup(srv, &node->name, name, strlen(name)))
        return pstrhttp__fail_at(
            node, ENOMEM, "pstrhttp_name", "out of memory"
        );

    return 0;
}

PSTR_API pstrhttp_node_t *pstrhttp_static(
    pstrhttp_node_t *parent, const char *prefix, const char *dir, unsigned flags
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_static");
    pstrhttp_node_t *node;

    if (!srv)
        return parent ? &parent->srv->dead : NULL;

    if (!dir || !*dir) {
        pstrhttp__fail_at(parent, EINVAL, "pstrhttp_static", "no directory");
        return &srv->dead;
    }

    node = new_node(
        parent, PSTRHTTP__NODE_STATIC, prefix, false, "pstrhttp_static"
    );
    if (node->kind == PSTRHTTP__NODE_DEAD)
        return node;

    if (pstrhttp__strdup(srv, &node->dir, dir, strlen(dir))) {
        pstrhttp__fail_at(parent, ENOMEM, "pstrhttp_static", "out of memory");
        return &srv->dead;
    }

    node->methods = PSTRHTTP_GET | PSTRHTTP_HEAD;
    node->fileFlags = flags;
    return node;
}

PSTR_API pstrhttp_node_t *pstrhttp_ws(
    pstrhttp_node_t *parent, const char *path, const struct pstrhttp_ws_vt *vt
) {
    pstrhttp_t *srv = pstrhttp__usable(parent, "pstrhttp_ws");
    pstrhttp_node_t *node;

    if (!srv)
        return parent ? &parent->srv->dead : NULL;

    if (!vt || !vt->message) {
        pstrhttp__fail_at(parent, EINVAL, "pstrhttp_ws", "no message callback");
        return &srv->dead;
    }

    node = new_node(parent, PSTRHTTP__NODE_WS, path, false, "pstrhttp_ws");
    if (node->kind != PSTRHTTP__NODE_DEAD) {
        node->methods = PSTRHTTP_GET;
        node->ws = vt;
    }
    return node;
}

/* ------------------------------------------------------------------------ */
/* Hooks and bodies                                                         */
/* ------------------------------------------------------------------------ */

int pstrhttp__use(
    pstrhttp_node_t *node,
    enum pstrhttp_phase phase,
    pstrhttp_fn *hook,
    void *data,
    const char *call
) {
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    pstrhttp__hook h = { hook, data };

    if (!srv)
        return pstrhttp__sticky(node);

    if ((unsigned)phase > PSTRHTTP_PHASE_ERROR || !hook)
        return pstrhttp__fail_at(node, EINVAL, call, "invalid phase or hook");

    if (lazy_vecs(node) || vecpush(node->hooks[phase], &h, 1))
        return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");

    return 0;
}

PSTR_API int pstrhttp_use(
    pstrhttp_node_t *node, enum pstrhttp_phase phase, pstrhttp_fn *hook
) {
    return pstrhttp__use(node, phase, hook, NULL, "pstrhttp_use");
}

PSTR_API int pstrhttp_body_limit(pstrhttp_node_t *node, size_t limit) {
    pstrhttp_t *srv = pstrhttp__usable(node, "pstrhttp_body_limit");

    if (!srv)
        return pstrhttp__sticky(node);

    node->hasBodyLimit = true;
    node->bodyLimit = limit;
    return 0;
}

static int body_mode(
    pstrhttp_node_t *node,
    enum pstrhttp__body mode,
    void (*fn)(void),
    size_t limit,
    const char *name
) {
    pstrhttp_t *srv = pstrhttp__usable(node, name);

    if (!srv)
        return pstrhttp__sticky(node);

    if (node->kind != PSTRHTTP__NODE_ROUTE)
        return pstrhttp__fail_at(
            node, EINVAL, name, "only routes receive bodies"
        );
    if (!fn)
        return pstrhttp__fail_at(node, EINVAL, name, "no callback");

    node->bodyMode = mode;
    node->bodyFn = fn;
    node->bodyStreamLimit = limit;
    return 0;
}

PSTR_API int pstrhttp_body_stream(
    pstrhttp_node_t *route, pstrhttp_data_fn *fn, size_t limit
) {
    return body_mode(
        route,
        PSTRHTTP__BODY_STREAM,
        (void (*)(void))fn,
        limit,
        "pstrhttp_body_stream"
    );
}

PSTR_API int pstrhttp_body_multipart(
    pstrhttp_node_t *route, pstrhttp_part_fn *fn, size_t limit
) {
    return body_mode(
        route,
        PSTRHTTP__BODY_MULTIPART,
        (void (*)(void))fn,
        limit,
        "pstrhttp_body_multipart"
    );
}

/* ------------------------------------------------------------------------ */
/* Keyed values                                                             */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_set(
    pstrhttp_node_t *node,
    const pstrhttp_key_t *key,
    void *value,
    pstrhttp_free_fn *free
) {
    pstrhttp_t *srv = pstrhttp__usable(node, "pstrhttp_set");
    pstrhttp__value entry = { key, value, free };

    if (!srv) {
        /* Ownership passes to the server even when the call fails. */
        if (free)
            free(value);
        return pstrhttp__sticky(node);
    }

    if (!key) {
        if (free)
            free(value);
        return pstrhttp__fail_at(node, EINVAL, "pstrhttp_set", "no key");
    }

    if (lazy_vecs(node)) {
        if (free)
            free(value);
        return pstrhttp__fail_at(node, ENOMEM, "pstrhttp_set", "out of memory");
    }

    VECFOREACH(node->values, it) {
        if (it->key == key) {
            if (it->free && it->value != value)
                it->free(it->value);
            *it = entry;
            return 0;
        }
    }

    if (vecpush(node->values, &entry, 1)) {
        if (free)
            free(value);
        return pstrhttp__fail_at(node, ENOMEM, "pstrhttp_set", "out of memory");
    }

    return 0;
}

PSTR_API int pstrhttp_require(
    pstrhttp_node_t *node, const pstrhttp_key_t *key
) {
    pstrhttp_t *srv = pstrhttp__usable(node, "pstrhttp_require");
    pstrhttp__key k = key;

    if (!srv)
        return pstrhttp__sticky(node);

    if (!key)
        return pstrhttp__fail_at(node, EINVAL, "pstrhttp_require", "no key");

    if (lazy_vecs(node) || vecpush(node->required, &k, 1))
        return pstrhttp__fail_at(
            node, ENOMEM, "pstrhttp_require", "out of memory"
        );

    return 0;
}

PSTR_API void *pstrhttp_lookup(
    const pstrhttp_node_t *node, const pstrhttp_key_t *key
) {
    for (; node; node = node->parent) {
        if (!node->values)
            continue;

        VECFOREACH(node->values, it) {
            if (it->key == key)
                return it->value;
        }
    }

    return NULL;
}
