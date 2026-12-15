/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Built-in HTTP/1.1 backend. Implemented in M8 (see CLAUDE.md). */

#include "backend.h"

const struct pstrhttp__backend pstrhttp__backend_http1 = PSTRHTTP__BACKEND_STUB(
    "http1", PSTRHTTP_BACKEND_HTTP1
);
