/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Server lifecycle and shared helpers. */

#include "core/server.h"
#include "backend/backend.h"
#include "core/ctx.h"
#include "core/router.h"
#include "core/tree.h"
#include "core/worker.h"
#include "ws/ws.h"

#include <allocator_std.h>
#include <cpolyfill/random.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Backends                                                                 */
/* ------------------------------------------------------------------------ */

/* Order of preference for PSTRHTTP_BACKEND_AUTO: the built-in server is
   faster and notices clients that leave while suspended. FastCGI is never
   chosen automatically: it only works behind a web server. */
static const struct pstrhttp__backend *const auto_order[] = {
#ifdef PSTRHTTP_HAS_HTTP1
    &pstrhttp__backend_http1,
#endif
#ifdef PSTRHTTP_HAS_MICROHTTPD
    &pstrhttp__backend_microhttpd,
#endif
    NULL,
};

/* The first one that can do TLS, if it is wanted. Only the options count,
   not the tree, so the choice is easy to foresee. */
static const struct pstrhttp__backend *auto_backend(bool tls) {
    const struct pstrhttp__backend *const *b = auto_order;

    while (*b && tls && !((*b)->caps & PSTRHTTP__CAP_TLS))
        b++;
    return *b;
}

const struct pstrhttp__backend *pstrhttp__backend_find(
    enum pstrhttp_backend id
) {
    switch (id) {
#ifdef PSTRHTTP_HAS_MICROHTTPD
    case PSTRHTTP_BACKEND_MICROHTTPD:
        return &pstrhttp__backend_microhttpd;
#endif
#ifdef PSTRHTTP_HAS_FASTCGI
    case PSTRHTTP_BACKEND_FASTCGI:
        return &pstrhttp__backend_fastcgi;
#endif
#ifdef PSTRHTTP_HAS_HTTP1
    case PSTRHTTP_BACKEND_HTTP1:
        return &pstrhttp__backend_http1;
#endif
    default:
        return NULL;
    }
}

PSTR_API int pstrhttp_has_backend(enum pstrhttp_backend backend) {
    return pstrhttp__backend_find(backend) != NULL;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

void *pstrhttp__alloc(pstrhttp_t *srv, size_t size) {
    return zallocate(srv->allocator, size);
}

void pstrhttp__free(pstrhttp_t *srv, void *ptr, size_t size) {
    if (ptr)
        deallocate(srv->allocator, ptr, size);
}

static void vlog(pstrhttp_t *srv, int level, const char *format, va_list ap) {
    char buffer[512];

    if (!srv->opt.log)
        return;

    vsnprintf(buffer, sizeof(buffer), format, ap);
    srv->opt.log(srv->opt.logUser, level, buffer);
}

void pstrhttp__log(pstrhttp_t *srv, int level, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vlog(srv, level, format, ap);
    va_end(ap);
}

int pstrhttp__fail(pstrhttp_t *srv, int error, const char *format, ...) {
    va_list ap;

    if (srv->error)
        return error;

    srv->error = error;
    va_start(ap, format);
    vlog(srv, PSTRHTTP_LOG_ERROR, format, ap);
    va_end(ap);
    return error;
}

PSTR_API int pstrhttp_fail(
    pstrhttp_node_t *node, int error, const char *format, ...
) {
    va_list ap;

    if (error <= 0 || !format)
        error = EINVAL;
    /* NULL is a node whose creation failed, which is recorded already. */
    if (!node || node->srv->error)
        return error;

    node->srv->error = error;
    if (format) {
        va_start(ap, format);
        vlog(node->srv, PSTRHTTP_LOG_ERROR, format, ap);
        va_end(ap);
    }
    return error;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                */
/* ------------------------------------------------------------------------ */

/* Picks the backend from the options. Returns NULL with `*error` set. */
static const struct pstrhttp__backend *select_backend(
    const struct pstrhttp_opt *opt, int *error
) {
    enum pstrhttp_backend id = opt->backend;
    const struct pstrhttp__backend *backend;

    if (opt->backendOptions) {
        enum pstrhttp_backend wanted;
        memcpy(&wanted, opt->backendOptions, sizeof(wanted));

        if (wanted == PSTRHTTP_BACKEND_AUTO
            || (id != PSTRHTTP_BACKEND_AUTO && id != wanted)) {
            *error = EINVAL;
            return NULL;
        }
        id = wanted;
    }

    backend = id == PSTRHTTP_BACKEND_AUTO
        ? auto_backend(opt->tls.certFile != NULL)
        : pstrhttp__backend_find(id);
    if (!backend) {
        *error = ENOTSUP;
        return NULL;
    }

    /* Workers take over parked connections. */
    if ((opt->tls.certFile && !(backend->caps & PSTRHTTP__CAP_TLS))
        || ((opt->flags & PSTRHTTP_OPT_SOCKET)
            && !(backend->caps & PSTRHTTP__CAP_SOCKET))
        || (opt->workers && !(backend->caps & PSTRHTTP__CAP_SUSPEND))) {
        *error = ENOTSUP;
        return NULL;
    }

    return backend;
}

/* Allocates a server that `pstrhttp__destroy` can take. NULL without
   memory. */
static pstrhttp_t *new_server(const struct pstrhttp_opt *opt) {
    allocator_t *allocator = opt->allocator ? opt->allocator
                                            : &standard_allocator;
    pstrhttp_t *srv = zallocate(allocator, sizeof(*srv));

    if (!srv)
        return NULL;
    if (pf_mtx_init(&srv->orphanLock, pf_mtx_plain) != pf_thrd_success)
        goto fail_alloc;
    if (pf_cnd_init(&srv->orphanCond) != pf_thrd_success)
        goto fail_lock;
    PF_ATOMIC_STORE(&srv->stopTimeout, PSTRHTTP__NO_STOP);

    srv->opt = *opt;
    srv->allocator = allocator;
    srv->idBase = pf_random_u64();
    srv->state = PSTRHTTP__INIT;
    arena_allocator_init(&srv->arena, allocator);
    pstrhttp__tree_init(srv);

    srv->nodes = vecnew(pstrhttp_node_t *, pstrhttp__arena(srv));
    if (!srv->nodes || pstrhttp__pool_init(srv)) {
        pstrhttp__destroy(srv);
        return NULL;
    }
    return srv;

fail_lock:
    pf_mtx_destroy(&srv->orphanLock);
fail_alloc:
    deallocate(allocator, srv, sizeof(*srv));
    return NULL;
}

/* Lets the user build the tree, and compiles it. Errors are sticky. */
static void build_tree(pstrhttp_t *srv) {
    int error = srv->opt.init(&srv->root, srv->opt.user);

    if (error > 0)
        pstrhttp__fail(
            srv, error, "initialization callback failed: %s", strerror(error)
        );
    else if (error < 0)
        pstrhttp__fail(
            srv,
            EINVAL,
            "initialization callback returned %d, expected 0 or "
            "a positive errno code",
            error
        );
    pstrhttp__compile(srv);
}

int pstrhttp__build(const struct pstrhttp_opt *opt, pstrhttp_t **out) {
    pstrhttp_t *srv;
    int error;

    *out = NULL;
    if (!opt || !opt->init)
        return EINVAL;
    srv = new_server(opt);
    if (!srv)
        return ENOMEM;

    build_tree(srv);
    error = srv->error;
    if (!error)
        error = pstrhttp__workers_start(srv);
    if (!error && srv->hasWs)
        error = pstrhttp__wsloop_start(srv);
    if (error) {
        pstrhttp__destroy(srv);
        return error;
    }

    srv->state = PSTRHTTP__READY;
    *out = srv;
    return 0;
}

void pstrhttp__destroy(pstrhttp_t *srv) {
    allocator_t *allocator = srv->allocator;

    /* WebSocket connections first: one not yet open holds a context. */
    pstrhttp__wsloop_stop(srv);
    /* Cancelled exchanges hold contexts until the user resumes them. */
    pstrhttp__orphans_wait(srv);
    pstrhttp__workers_stop(srv);
    pstrhttp__pool_free(srv);
    pf_cnd_destroy(&srv->orphanCond);
    pf_mtx_destroy(&srv->orphanLock);
    pstrhttp__tree_free(srv);
    arena_allocator_free(&srv->arena);
    deallocate(allocator, srv, sizeof(*srv));
}

PSTR_API pstrhttp_t *pstrhttp_open(const struct pstrhttp_opt *options) {
    const struct pstrhttp__backend *backend;
    pstrhttp_t *srv;
    int error = 0;

    if (!options || !options->init) {
        errno = EINVAL;
        return NULL;
    }

    backend = select_backend(options, &error);
    if (!backend) {
        errno = error;
        return NULL;
    }

    error = pstrhttp__build(options, &srv);
    if (error) {
        errno = error;
        return NULL;
    }

    srv->backend = backend;
    if (srv->hasWs && !(backend->caps & PSTRHTTP__CAP_WS)) {
        pstrhttp__log(
            srv,
            PSTRHTTP_LOG_ERROR,
            "the %s backend doesn't support WebSockets",
            backend->name
        );
        pstrhttp__destroy(srv);
        errno = ENOTSUP;
        return NULL;
    }

    error = backend->create(srv);
    if (error) {
        pstrhttp__log(
            srv,
            PSTRHTTP_LOG_ERROR,
            "%s backend: %s",
            backend->name,
            strerror(error)
        );
        pstrhttp__destroy(srv);
        errno = error;
        return NULL;
    }

    return srv;
}

PSTR_API int pstrhttp_run(pstrhttp_t *srv) {
    int error;

    if (!srv || srv->state != PSTRHTTP__READY)
        return EINVAL;

    srv->state = PSTRHTTP__RUNNING;
    error = srv->backend->run(srv);
    srv->state = PSTRHTTP__STOPPED;
    return error;
}

PSTR_API int pstrhttp_start(pstrhttp_t *srv) {
    int error;

    if (!srv || srv->state != PSTRHTTP__READY)
        return EINVAL;

    error = srv->backend->start(srv);
    if (!error)
        srv->state = PSTRHTTP__RUNNING;
    return error;
}

PSTR_API void pstrhttp_stop(pstrhttp_t *srv, unsigned timeoutMs) {
    unsigned current;

    /* Async-signal-safe: a lock-free atomic and the backend's wake. The
       smallest timeout wins, so a second stop can shorten the wait. */
    if (!srv || !srv->backend)
        return;

    if (timeoutMs == PSTRHTTP__NO_STOP)
        timeoutMs--;
    current = PF_ATOMIC_LOAD(&srv->stopTimeout);
    while (timeoutMs < current
           && !PF_ATOMIC_COMPARE_EXCHANGE_WEAK(
               &srv->stopTimeout, &current, timeoutMs
           ))
        ;

    srv->backend->stop(srv);
}

PSTR_API void pstrhttp_close(pstrhttp_t *srv) {
    if (!srv)
        return;

    if (srv->state == PSTRHTTP__RUNNING) {
        /* Without an earlier stop, parked exchanges are cancelled. */
        if (pstrhttp__stop_timeout(srv) == PSTRHTTP__NO_STOP)
            pstrhttp_stop(srv, 0);
        else
            srv->backend->stop(srv);
        srv->backend->join(srv);
    }

    srv->backend->destroy(srv);
    pstrhttp__destroy(srv);
}

PSTR_API int pstrhttp_port(const pstrhttp_t *srv) {
    return srv ? srv->backend->port(srv) : 0;
}

PSTR_API pstrhttp_node_t *pstrhttp_root(pstrhttp_t *srv) {
    return srv ? &srv->root : NULL;
}
