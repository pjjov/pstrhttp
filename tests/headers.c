/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Checks that each public header compiles on its own as C. The backend
    headers include http.h first, so including them first checks that. */

#include <pstring/http/fastcgi.h>
#include <pstring/http/microhttpd.h>
#ifdef PSTRHTTP_TEST_JSON
    #include <pstring/http/json.h>
    #include <pstring/http/view.h>
#endif
#ifdef PSTRHTTP_TEST_TEMPLATE
    #include <pstring/http/template.h>
#endif
#include <pstring/http.h>

int main(void) { return 0; }
