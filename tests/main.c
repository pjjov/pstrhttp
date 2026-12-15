/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#include "tests.h"

static const pf_suite_t suites[] = {
    { "lifecycle", 1, lifecycle_tests }, { "path", 1, path_tests },
    { "tree", 1, tree_tests },           { "router", 1, router_tests },
    { "pipeline", 1, pipeline_tests },   { "request", 1, request_tests },
    { "response", 1, response_tests },   { 0 },
};

int main(int argc, char **argv) { return pf_test_main(argc, argv, suites); }
