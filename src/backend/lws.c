/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libwebsockets backend. Implemented in M9 (see CLAUDE.md). */

#include "backend.h"

const struct pstrhttp__backend pstrhttp__backend_lws = PSTRHTTP__BACKEND_STUB(
    "lws", PSTRHTTP_BACKEND_LWS
);
