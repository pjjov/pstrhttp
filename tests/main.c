/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#include "tests.h"

/* clang-format off */
static const pf_suite_t suites[] = {
    { "lifecycle", 1, lifecycle_tests },
    { "syntax", 1, syntax_tests },
    { "path", 1, path_tests },
    { "tree", 1, tree_tests },
    { "router", 1, router_tests },
    { "pipeline", 1, pipeline_tests },
    { "request", 1, request_tests },
    { "response", 1, response_tests },
    { "multipart", 1, multipart_tests },
    { "file", 1, file_tests },
    { "static", 1, static_tests },
    { "stream", 1, stream_tests },
    { "security", 1, security_tests },
    { "compress", 1, compress_tests },
    { "wsframe", 1, wsframe_tests },
    { "ws", 1, ws_tests },
    { "worker", 1, worker_tests },
    { "microhttpd", 1, microhttpd_tests },
    { "http1", 1, http1_tests },
#ifdef PSTRHTTP_HAS_HTTP1
    { "h1", 1, h1_tests },
    { "http1-only", 1, http1_only_tests },
#endif
#ifdef PSTRHTTP_HAS_FASTCGI
    { "fcgi", 1, fcgi_tests },
    #ifdef GATEWAY
    { "fastcgi", 1, fastcgi_tests },
    #endif
    { "fastcgi-only", 1, fastcgi_only_tests },
#endif
#ifdef PSTRHTTP_TEST_JSON
    { "json", 1, json_tests },
    { "view", 1, view_tests },
#endif
#ifdef PSTRHTTP_TEST_TEMPLATE
    { "template", 1, template_tests },
#endif
    { 0 },
};
/* clang-format on */

int main(int argc, char **argv) { return pf_test_main(argc, argv, suites); }
