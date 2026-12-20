/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Worker pool: `opt.workers` threads receiving offloaded contexts from a
    bounded channel (see "Workers" in pipeline.c). A full channel makes
    the sending I/O thread wait, which slows down accepting new work
    instead of queueing without bound. The pool lives from `pstrhttp_open`
    (or `pstrhttp__build`) to `pstrhttp_close`, so `pstrhttp_dispatch`
    uses it too. */

#include "core/worker.h"
#include "core/ctx.h"
#include "core/pipeline.h"
#include "core/server.h"

#include <errno.h>
#include <iter/iter.h>

/** Channel slots per worker. */
#define SLOTS_PER_WORKER 16

static int worker_main(void *arg) {
    pstrhttp_t *srv = arg;
    pstrhttp_ctx_t *slot;

    ITERFOREACH(channeliter(srv->work, &slot), ctx)
    pstrhttp__worker_run(*ctx);
    return 0;
}

int pstrhttp__workers_start(pstrhttp_t *srv) {
    size_t count = srv->opt.workers;

    if (count == 0)
        return 0;

    srv->work = channelnew(
        pstrhttp_ctx_t *, count * SLOTS_PER_WORKER, srv->allocator
    );
    srv->workers = pstrhttp__alloc(srv, count * sizeof(*srv->workers));
    if (!srv->work || !srv->workers) {
        pstrhttp__workers_stop(srv);
        return ENOMEM;
    }

    for (; srv->workerCount < count; srv->workerCount++) {
        if (pf_thrd_create(&srv->workers[srv->workerCount], worker_main, srv)
            != pf_thrd_success) {
            pstrhttp__log(
                srv, PSTRHTTP_LOG_ERROR, "can't start worker threads"
            );
            pstrhttp__workers_stop(srv);
            return EAGAIN;
        }
    }
    return 0;
}

void pstrhttp__workers_stop(pstrhttp_t *srv) {
    if (srv->work)
        channelclose(srv->work);

    for (size_t i = 0; i < srv->workerCount; i++)
        pf_thrd_join(srv->workers[i], NULL);

    if (srv->work)
        channelfree(srv->work);
    pstrhttp__free(srv, srv->workers, srv->opt.workers * sizeof(*srv->workers));
    srv->work = NULL;
    srv->workers = NULL;
    srv->workerCount = 0;
}
