/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Failures, and the worker side of the pipeline. Backends drive it
    with the `pstrhttp__exchange_*` functions of backend.h. */

#ifndef PSTRHTTP_PIPELINE_H
#define PSTRHTTP_PIPELINE_H

#include <pstring/http.h>

/** Records a failure with an errno code (status 500). */
void pstrhttp__fail_errno(pstrhttp_ctx_t *ctx, int errnum);

/** Replaces the response with the default rendering of the failure. */
void pstrhttp__render_error(pstrhttp_ctx_t *ctx);

/** Runs the pipeline of an offloaded context on the calling worker until
    it suspends or needs its I/O thread back (body or response), then
    unparks it. */
void pstrhttp__worker_run(pstrhttp_ctx_t *ctx);

#endif /* PSTRHTTP_PIPELINE_H */
