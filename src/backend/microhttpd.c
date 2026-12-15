/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  libmicrohttpd backend. Implemented in M3 (see CLAUDE.md). */

#include "backend.h"

const struct pstrhttp__backend
    pstrhttp__backend_microhttpd = PSTRHTTP__BACKEND_STUB(
        "microhttpd", PSTRHTTP_BACKEND_MICROHTTPD
    );
