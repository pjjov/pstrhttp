/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  The worker pool. */

#ifndef PSTRHTTP_WORKER_H
#define PSTRHTTP_WORKER_H

#include <pstring/http.h>

/** Starts `opt.workers` threads, if any. Returns 0 or an errno code. */
int pstrhttp__workers_start(pstrhttp_t *srv);

/** Closes the work channel and joins the workers. Contexts must not be
    offloaded anymore. */
void pstrhttp__workers_stop(pstrhttp_t *srv);

#endif /* PSTRHTTP_WORKER_H */
