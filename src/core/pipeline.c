/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The request pipeline, a state machine that can stop at any step and
    continue later, on another call of `pstrhttp__exchange_run`:

        BEFORE -> BODY -> HANDLER -> AFTER -> SEND
                     \       \        ^
                      `-------`-> ERROR

    A step that fails (BEFORE, BODY, HANDLER or an AFTER hook) moves to
    ERROR, which then continues with AFTER. `ctx->index` is the next hook
    of the current stage, and `ctx->depthLimit` keeps ERROR and AFTER to
    the nodes whose BEFORE hooks ran. AFTER ends with a step of its own that
    compresses the response (`pstrhttp__compress`).

    Suspension: `pstrhttp_suspend` sets `ctx->suspend` to SET. When the
    step returns, the backend parks the connection and SET becomes PARKED.
    `pstrhttp_resume` stores the result and moves SET or PARKED to
    RESUMED; from PARKED it also unparks. If it wins the race against
    parking, the pipeline unparks itself. Either way the backend calls
    `exchange_run` again, which applies the stored result.

    Workers: with a pool, `call` doesn't run user code on the backend's
    thread. It parks the connection (`offloaded`) and sends the context to
    the pool; the worker runs steps until the body is needed or the
    response is ready, and unparks so the backend's thread continues. A
    step suspended on a worker needs no second park: the connection is
    still parked, and a resume that wins the race is applied in place.

    Cancellation: shutdown moves PARKED to CANCELLED
    (`pstrhttp__exchange_cancel`); `pstrhttp_resume` then only returns
    the context to the pool.
*/

#include "core/pipeline.h"
#include "backend/backend.h"
#include "core/ctx.h"
#include "core/router.h"
#include "core/server.h"
#include "core/tree.h"
#include "http/file.h"
#include "http/request.h"
#include "http/response.h"
#include "middleware/middleware.h"
#include "proto/multipart.h"
#include "proto/syntax.h"
#include "ws/ws.h"

#include <cpolyfill/errno.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Errors                                                                   */
/* ------------------------------------------------------------------------ */

static void fail(pstrhttp_ctx_t *ctx, int status, int errnum) {
    ctx->failed = true;
    ctx->errStatus = status;
    ctx->errnum = errnum;
    ctx->hasMessage = false;
    ctx->errMessage = (pstring_t) { 0 };
}

void pstrhttp__fail_errno(pstrhttp_ctx_t *ctx, int errnum) {
    fail(ctx, 500, errnum);
}

static void vthrow(
    pstrhttp_ctx_t *ctx, int status, const char *fmt, va_list ap
) {
    va_list copy;
    char *buf;
    int n;

    fail(ctx, status >= 400 && status <= 599 ? status : 500, 0);
    if (!fmt)
        return;

    va_copy(copy, ap);
    n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0)
        return;

    /* Without memory the reason phrase is sent instead. */
    buf = allocate(pstrhttp__ctx_arena(ctx), (size_t)n + 1);
    if (!buf)
        return;

    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    ctx->errMessage = pstrhttp__slice(buf, (size_t)n);
    ctx->hasMessage = true;
}

static void throwf(pstrhttp_ctx_t *ctx, int status, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vthrow(ctx, status, fmt, ap);
    va_end(ap);
}

PSTR_API int pstrhttp_throw(
    pstrhttp_ctx_t *ctx, int status, const char *format, ...
) {
    va_list ap;

    if (!ctx)
        return PSTRHTTP_ERROR;

    va_start(ap, format);
    vthrow(ctx, status, format, ap);
    va_end(ap);
    return PSTRHTTP_ERROR;
}

PSTR_API int pstrhttp_error(
    pstrhttp_ctx_t *ctx, const pstring_t **message, int *errnum
) {
    if (message)
        *message = ctx && ctx->failed && ctx->hasMessage ? &ctx->errMessage
                                                         : NULL;
    if (errnum)
        *errnum = ctx && ctx->failed ? ctx->errnum : 0;

    return ctx && ctx->failed ? ctx->errStatus : 0;
}

void pstrhttp__render_error(pstrhttp_ctx_t *ctx) {
    const char *text = pstrhttp__reason(ctx->errStatus);
    size_t length = strlen(text);

    if (ctx->hasMessage) {
        text = pstrbuf(&ctx->errMessage);
        length = pstrlen(&ctx->errMessage);
    }

    if (pstrhttp_send(ctx, ctx->errStatus, NULL, text, length) < 0) {
        /* Out of memory: at least the status is right. */
        ctx->status = ctx->errStatus;
        pstrhttp__body_reset(ctx);
    }
}

/* ------------------------------------------------------------------------ */
/* Suspension                                                               */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_suspend(pstrhttp_ctx_t *ctx) {
    if (ctx)
        PF_ATOMIC_STORE(&ctx->suspend, PSTRHTTP__SUSP_SET);
    return PSTRHTTP_PENDING;
}

PSTR_API void pstrhttp_resume(pstrhttp_ctx_t *ctx, int result) {
    const struct pstrhttp__backend *backend;
    int expected;

    if (!ctx)
        return;

    /* Once the state is RESUMED the owner may finish the exchange and
       recycle `ctx`, so read what is needed first. */
    backend = ctx->backend;
    ctx->resumeResult = result;

    expected = PSTRHTTP__SUSP_SET;
    if (PF_ATOMIC_COMPARE_EXCHANGE_STRONG(
            &ctx->suspend, &expected, PSTRHTTP__SUSP_RESUMED
        ))
        return;

    expected = PSTRHTTP__SUSP_PARKED;
    if (PF_ATOMIC_COMPARE_EXCHANGE_STRONG(
            &ctx->suspend, &expected, PSTRHTTP__SUSP_RESUMED
        )) {
        backend->unpark(ctx);
        return;
    }

    /* Cancelled by shutdown: nothing is left to run. Otherwise the
       exchange wasn't suspended: a second resume is ignored, as
       documented. */
    if (expected == PSTRHTTP__SUSP_CANCELLED)
        pstrhttp__orphan_done(ctx);
}

bool pstrhttp__exchange_cancel(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    int expected = PSTRHTTP__SUSP_PARKED;

    PF_ATOMIC_STORE(&ctx->aborted, 1);

    /* Counted first: the resume may come as soon as the state changes. */
    pstrhttp__orphan_add(srv);

    if (PF_ATOMIC_COMPARE_EXCHANGE_STRONG(
            &ctx->suspend, &expected, PSTRHTTP__SUSP_CANCELLED
        ))
        return true;

    pstrhttp__orphan_remove(srv);
    return false;
}

/* ------------------------------------------------------------------------ */
/* Steps                                                                    */
/* ------------------------------------------------------------------------ */

static void enter_error(pstrhttp_ctx_t *ctx, size_t depth, size_t afterIndex) {
    ctx->stage = PSTRHTTP__STAGE_ERROR;
    ctx->index = 0;
    ctx->afterIndex = afterIndex;
    if (depth < ctx->depthLimit)
        ctx->depthLimit = depth;
    ctx->errorRan = true;
    ctx->status = ctx->errStatus;
}

static void enter_after(pstrhttp_ctx_t *ctx, size_t index) {
    ctx->stage = PSTRHTTP__STAGE_AFTER;
    ctx->index = index;
}

/* Turns a step result into a recorded failure. Returns true if it is
   one. */
static bool is_failure(pstrhttp_ctx_t *ctx, int rc) {
    if (rc >= PSTRHTTP_NEXT && rc <= PSTRHTTP_PENDING)
        return false;

    if (rc < 0) {
        pstrhttp__fail_errno(ctx, -rc);
    } else if (rc != PSTRHTTP_ERROR) {
        pstrhttp_log(ctx, PSTRHTTP_LOG_ERROR, "step returned %d", rc);
        pstrhttp__fail_errno(ctx, EINVAL);
    } else if (!ctx->failed) {
        /* PSTRHTTP_ERROR without pstrhttp_throw. */
        fail(ctx, 500, 0);
    }
    return true;
}

/* Applies the result of the step at `ctx->stage`/`ctx->index`. */
static void apply(pstrhttp_ctx_t *ctx, int rc) {
    const struct pstrhttp__route *route = ctx->route;
    bool failed = is_failure(ctx, rc);

    switch (ctx->stage) {
    case PSTRHTTP__STAGE_BEFORE: {
        size_t depth = vecget(route->before, ctx->index).depth;

        if (failed) {
            enter_error(ctx, depth, 0);
        } else if (rc == PSTRHTTP_END) {
            ctx->depthLimit = depth;
            enter_after(ctx, 0);
        } else {
            ctx->index++;
        }
        break;
    }

    case PSTRHTTP__STAGE_HANDLER:
        if (failed)
            enter_error(ctx, SIZE_MAX, 0);
        else
            enter_after(ctx, 0);
        break;

    case PSTRHTTP__STAGE_ERROR:
        /* A new failure replaces the old one; the next hooks see it. */
        if (!failed && rc == PSTRHTTP_END)
            enter_after(ctx, ctx->afterIndex);
        else
            ctx->index++;
        break;

    case PSTRHTTP__STAGE_AFTER:
        if (failed && !ctx->errorRan) {
            enter_error(
                ctx, vecget(route->after, ctx->index).depth, ctx->index + 1
            );
        } else {
            /* A second failure goes straight to the default rendering,
               so ERROR and AFTER can't loop. */
            if (failed)
                pstrhttp__render_error(ctx);
            ctx->index++;
        }
        break;

    default:
        break;
    }
}

/* Parks the connection and hands `ctx` to the worker pool. */
static void offload(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;

    ctx->backend->park(ctx);
    ctx->offloaded = true;

    /* The channel only closes in `pstrhttp_close`, once no exchange is
       left; should it fail anyway, this thread does the worker's job. */
    if (channelsend(srv->work, &ctx))
        pstrhttp__worker_run(ctx);
}

/* Calls a hook or handler, or offloads it to a worker. Returns true if
   the exchange is parked. */
static bool call(pstrhttp_ctx_t *ctx, pstrhttp_fn *fn) {
    bool offloaded = ctx->offloaded;
    int rc, expected;

    if (ctx->srv->work && !ctx->onWorker) {
        offload(ctx);
        return true;
    }

    rc = fn(ctx);
    if (PF_ATOMIC_LOAD(&ctx->suspend) == PSTRHTTP__SUSP_NONE) {
        if (rc == PSTRHTTP_PENDING) {
            pstrhttp_log(
                ctx,
                PSTRHTTP_LOG_ERROR,
                "step returned PSTRHTTP_PENDING without pstrhttp_suspend"
            );
            rc = -EINVAL;
        }
        apply(ctx, rc);
        return false;
    }

    /* Suspended, whatever the step returned: `pstrhttp_resume` may
       already be on its way. */
    if (rc != PSTRHTTP_PENDING)
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_WARN,
            "step called pstrhttp_suspend but returned %d",
            rc
        );

    /* On a worker the connection is parked already. */
    if (!offloaded)
        ctx->backend->park(ctx);

    expected = PSTRHTTP__SUSP_SET;
    if (PF_ATOMIC_COMPARE_EXCHANGE_STRONG(
            &ctx->suspend, &expected, PSTRHTTP__SUSP_PARKED
        ))
        return true; /* `ctx` belongs to the resumer now */

    /* Resumed before parking finished. */
    if (!offloaded) {
        ctx->backend->unpark(ctx);
        return true;
    }
    PF_ATOMIC_STORE(&ctx->suspend, PSTRHTTP__SUSP_NONE);
    apply(ctx, ctx->resumeResult);
    return false;
}

/* Runs the next hook of `steps`, skipping those deeper than the limit.
   Returns 1 if parked, 0 after a step, -1 when the stage is over. */
static int next_hook(pstrhttp_ctx_t *ctx, vec(pstrhttp__step) steps) {
    pstrhttp__hook hook;

    while (ctx->index < veclen(steps)
           && vecget(steps, ctx->index).depth > ctx->depthLimit)
        ctx->index++;

    if (ctx->index >= veclen(steps))
        return -1;

    hook = vecget(steps, ctx->index).hook;
    ctx->hookData = hook.data;
    return call(ctx, hook.fn) ? 1 : 0;
}

/* Passes multipart parts to the route's callback. */
static int part_cb(
    void *user, const struct pstrhttp_part *part, const char *data, size_t n
) {
    pstrhttp_ctx_t *ctx = user;
    pstrhttp_part_fn *fn = (pstrhttp_part_fn *)ctx->route->node->bodyFn;
    int rc = fn(ctx, part, data, n);

    return rc > 0 ? rc : rc < 0 ? EINVAL : 0;
}

/* Prepares the multipart parser from `Content-Type`. Returns 0, or
   records the failure (415 or 400). */
static int multipart_begin(pstrhttp_ctx_t *ctx) {
    const pstring_t *type = pstrhttp_header(ctx, "Content-Type", 0);
    int rc;

    ctx->mp = allocate(pstrhttp__ctx_arena(ctx), sizeof(*ctx->mp));
    if (!ctx->mp) {
        pstrhttp__fail_errno(ctx, ENOMEM);
        return ENOMEM;
    }

    rc = pstrhttp__mp_init(
        ctx->mp,
        type ? pstrbuf(type) : NULL,
        type ? pstrlen(type) : 0,
        pstrhttp__ctx_arena(ctx),
        part_cb,
        ctx
    );
    if (rc == ENOTSUP)
        throwf(ctx, 415, "Expected multipart/form-data");
    else if (rc)
        throwf(ctx, 400, "Invalid multipart boundary");
    return rc;
}

/* BODY: decides how the body is read. Returns true if it is needed. */
static bool body_stage(pstrhttp_ctx_t *ctx) {
    const pstrhttp_node_t *node = ctx->route->node;

    if (!node || ctx->invalid) {
        ctx->stage = PSTRHTTP__STAGE_HANDLER;
        return false;
    }

    switch (ctx->input) {
    case PSTRHTTP__INPUT_WAITING: {
        uint64_t limit = node->bodyMode == PSTRHTTP__BODY_BUFFER
            ? ctx->route->bodyLimit
            : node->bodyStreamLimit;

        if (ctx->hasLength && ctx->contentLength > limit) {
            ctx->input = PSTRHTTP__INPUT_DISCARD;
            throwf(ctx, 413, NULL);
            enter_error(ctx, SIZE_MAX, 0);
            return false;
        }

        if (node->bodyMode == PSTRHTTP__BODY_MULTIPART
            && multipart_begin(ctx)) {
            ctx->input = PSTRHTTP__INPUT_DISCARD;
            enter_error(ctx, SIZE_MAX, 0);
            return false;
        }

        ctx->bodyLimit = limit;
        ctx->input = PSTRHTTP__INPUT_READING;
        if (node->bodyMode == PSTRHTTP__BODY_BUFFER && ctx->hasLength)
            pstrreserve(&ctx->body, (size_t)ctx->contentLength);
        return true;
    }

    case PSTRHTTP__INPUT_READING:
        return true;

    case PSTRHTTP__INPUT_DISCARD:
        if (ctx->bodyError == EMSGSIZE)
            throwf(ctx, 413, NULL);
        else if (ctx->bodyError == EBADMSG)
            throwf(ctx, 400, "Malformed multipart body");
        else
            pstrhttp__fail_errno(ctx, ctx->bodyError);
        enter_error(ctx, SIZE_MAX, 0);
        return false;

    default:
        ctx->stage = PSTRHTTP__STAGE_HANDLER;
        return false;
    }
}

/* HANDLER: the route handler, or the answer to a request without one.
   Returns true if parked. */
static bool handler_stage(pstrhttp_ctx_t *ctx) {
    const pstrhttp_node_t *node = ctx->route->node;

    if (ctx->invalid) {
        throwf(ctx, 400, "%s", ctx->invalid);
    } else if (!node && ctx->preflight) {
        apply(ctx, pstrhttp__cors_preflight(ctx));
        return false;
    } else if (!node && ctx->allowed) {
        char allow[128];

        pstrhttp__method_list(ctx->allowed, allow, sizeof(allow));
        pstrhttp__add_header(ctx, "Allow", 5, allow, strlen(allow));
        throwf(ctx, 405, NULL);
    } else if (!node) {
        throwf(ctx, 404, NULL);
    } else if (node->kind == PSTRHTTP__NODE_STATIC) {
        /* Blocking file I/O: offloaded like any handler. */
        return call(ctx, pstrhttp__static_serve);
    } else if (node->kind == PSTRHTTP__NODE_WS) {
        /* No user code: the handshake runs wherever the pipeline is. */
        apply(ctx, pstrhttp__ws_prepare(ctx));
        return false;
    } else if (!node->handler) {
        throwf(ctx, 501, NULL);
    } else {
        return call(ctx, node->handler);
    }

    enter_error(ctx, SIZE_MAX, 0);
    return false;
}

/* Hands a WebSocket handshake to the backend. Returns false if it can't
   be, with an error response instead. */
static bool upgrade(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    const struct pstrhttp__backend *backend = ctx->backend;
    int rc = pstrhttp__ws_headers(ctx);

    if (rc) {
        pstrhttp__fail_errno(ctx, rc);
        pstrhttp__render_error(ctx);
        return false;
    }

    /* `upgrade` may finish the exchange and recycle `ctx`. */
    ctx->stage = PSTRHTTP__STAGE_DONE;
    rc = backend->upgrade(ctx);
    if (rc)
        pstrhttp__log(
            srv,
            PSTRHTTP_LOG_ERROR,
            "%s backend: upgrading failed: %s",
            backend->name,
            strerror(rc)
        );
    return true;
}

/* Replaces or converts what the backend can't send. */
static void check_response(pstrhttp_ctx_t *ctx) {
    unsigned caps = ctx->backend->caps;

    /* Interim responses only exist as part of an upgrade. */
    if (ctx->status < 200) {
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "status %d can't be sent as a final response",
            ctx->status
        );
        ctx->status = 500;
        pstrhttp__body_reset(ctx);
    }

    /* A file body for a backend that can only send buffers. */
    if (ctx->resFd >= 0 && !(caps & PSTRHTTP__CAP_FD)) {
        int rc = pstrhttp__fd_to_body(ctx);

        if (rc) {
            pstrhttp_log(
                ctx,
                PSTRHTTP_LOG_ERROR,
                "reading the response file: %s",
                strerror(rc)
            );
            pstrhttp__fail_errno(ctx, rc);
            pstrhttp_remove_header(ctx, "Content-Range");
            pstrhttp__render_error(ctx);
        }
    }

    if (ctx->streaming && !(caps & PSTRHTTP__CAP_STREAM)) {
        pstrhttp_log(
            ctx,
            PSTRHTTP_LOG_ERROR,
            "the %s backend can't stream responses",
            ctx->backend->name
        );
        pstrhttp__fail_errno(ctx, ENOTSUP);
        pstrhttp__render_error(ctx);
    }
}

/* SEND: passes the response to the backend, which may finish the exchange
   and recycle `ctx`. */
static void send_stage(pstrhttp_ctx_t *ctx) {
    pstrhttp_t *srv = ctx->srv;
    const struct pstrhttp__backend *backend = ctx->backend;
    int rc;

    /* A WebSocket handshake, unless the 101 was replaced. */
    if (ctx->ws && ctx->status == 101 && upgrade(ctx))
        return;
    pstrhttp__ws_discard(ctx);
    check_response(ctx);

    ctx->stage = PSTRHTTP__STAGE_DONE;
    rc = backend->send(ctx);
    if (rc)
        pstrhttp__log(
            srv,
            PSTRHTTP_LOG_ERROR,
            "%s backend: sending a response failed: %s",
            backend->name,
            strerror(rc)
        );
}

/* Result of `run` on a worker: the backend's thread must continue. */
#define RUN_YIELD (-1)

/* Runs steps until the exchange parks, needs the body (RUN_BODY), or,
   on a worker, needs the backend (RUN_YIELD). */
static int run(pstrhttp_ctx_t *ctx) {
    const struct pstrhttp__route *route = ctx->route;
    int rc;

    for (;;) {
        switch (ctx->stage) {
        case PSTRHTTP__STAGE_BEFORE:
            rc = next_hook(ctx, route->before);
            if (rc > 0)
                return PSTRHTTP__RUN_OK;
            if (rc < 0)
                ctx->stage = PSTRHTTP__STAGE_BODY;
            break;

        case PSTRHTTP__STAGE_BODY:
            if (body_stage(ctx))
                return ctx->onWorker ? RUN_YIELD : PSTRHTTP__RUN_BODY;
            break;

        case PSTRHTTP__STAGE_HANDLER:
            if (handler_stage(ctx))
                return PSTRHTTP__RUN_OK;
            break;

        case PSTRHTTP__STAGE_ERROR:
            rc = next_hook(ctx, route->error);
            if (rc > 0)
                return PSTRHTTP__RUN_OK;
            if (rc < 0) {
                pstrhttp__render_error(ctx);
                enter_after(ctx, ctx->afterIndex);
            }
            break;

        case PSTRHTTP__STAGE_AFTER:
            rc = next_hook(ctx, route->after);
            if (rc > 0)
                return PSTRHTTP__RUN_OK;
            if (rc < 0 && pstrhttp__compress_wanted(ctx)) {
                /* Takes a while: offloaded like any hook. */
                if (call(ctx, pstrhttp__compress))
                    return PSTRHTTP__RUN_OK;
            } else if (rc < 0) {
                ctx->stage = PSTRHTTP__STAGE_SEND;
            }
            break;

        case PSTRHTTP__STAGE_SEND:
            if (ctx->onWorker)
                return RUN_YIELD;
            send_stage(ctx);
            return PSTRHTTP__RUN_OK;

        default:
            return PSTRHTTP__RUN_OK;
        }
    }
}

int pstrhttp__exchange_run(pstrhttp_ctx_t *ctx) {
    /* The connection is served by this thread again. */
    ctx->offloaded = false;
    ctx->onWorker = false;

    if (PF_ATOMIC_LOAD(&ctx->suspend) == PSTRHTTP__SUSP_RESUMED) {
        PF_ATOMIC_STORE(&ctx->suspend, PSTRHTTP__SUSP_NONE);
        apply(ctx, ctx->resumeResult);
    }

    return run(ctx);
}

void pstrhttp__worker_run(pstrhttp_ctx_t *ctx) {
    ctx->onWorker = true;

    /* Parked by a suspension: `ctx` belongs to the resumer. */
    if (run(ctx) == RUN_YIELD)
        ctx->backend->unpark(ctx);
}
