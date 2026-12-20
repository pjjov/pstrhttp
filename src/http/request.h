/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Request methods. */

#ifndef PSTRHTTP_REQUEST_H
#define PSTRHTTP_REQUEST_H

#include <pstring/http.h>

#include <stddef.h>

/** Writes the names of the methods in `mask` to `out` (`GET, POST`). */
void pstrhttp__method_list(unsigned mask, char *out, size_t size);

/** Returns the method bit of a method name, PSTRHTTP_OTHER if unknown. */
unsigned pstrhttp__method_bit(const pstring_t *name);

#endif /* PSTRHTTP_REQUEST_H */
