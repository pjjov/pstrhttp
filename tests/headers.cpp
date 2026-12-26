/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Checks that the public headers compile as C++. */

#include <pstring/http.h>
#include <pstring/http/fastcgi.h>
#include <pstring/http/microhttpd.h>
#ifdef PSTRHTTP_TEST_JSON
    #include <pstring/http/json.h>
    #include <pstring/http/view.h>
#endif
#ifdef PSTRHTTP_TEST_TEMPLATE
    #include <pstring/http/template.h>
#endif

int main() { return 0; }
