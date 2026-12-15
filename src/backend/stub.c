/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Placeholder backend functions, see PSTRHTTP__BACKEND_STUB. */

#include "backend.h"

#include <errno.h>

int pstrhttp__stub_create(pstrhttp_t *srv) {
    pstrhttp__log(
        srv,
        PSTRHTTP_LOG_ERROR,
        "%s backend is not implemented",
        srv->backend->name
    );
    return ENOSYS;
}

void pstrhttp__stub_server(pstrhttp_t *srv) { (void)srv; }

int pstrhttp__stub_run(pstrhttp_t *srv) {
    (void)srv;
    return ENOSYS;
}

int pstrhttp__stub_port(const pstrhttp_t *srv) {
    (void)srv;
    return 0;
}

int pstrhttp__stub_ctx(pstrhttp_ctx_t *ctx) {
    (void)ctx;
    return ENOSYS;
}

void pstrhttp__stub_ctx_void(pstrhttp_ctx_t *ctx) { (void)ctx; }
