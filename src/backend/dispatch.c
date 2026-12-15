/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  In-process test (pstrhttp_dispatch) backend. Implemented in M2 (see CLAUDE.md). */

#include "backend.h"

const struct pstrhttp__backend
    pstrhttp__backend_dispatch = PSTRHTTP__BACKEND_STUB(
        "dispatch", PSTRHTTP_BACKEND_AUTO
    );
