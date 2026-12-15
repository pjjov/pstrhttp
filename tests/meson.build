# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

header_args = serde_dep.found() ? ['-DPSTRHTTP_TEST_JSON'] : []

tests = executable(
    'pstrhttp-tests',
    'main.c',
    'helpers.c',
    'lifecycle.c',
    'path.c',
    'pipeline.c',
    'request.c',
    'response.c',
    'router.c',
    'tree.c',
    dependencies: [pstrhttp_internal_dep],
)

test('unit', tests, args: ['--tap'], protocol: 'tap')

# Header checks only need to compile and link.
test(
    'headers-c',
    executable(
        'headers-c',
        'headers.c',
        c_args: header_args,
        dependencies: [pstrhttp_dep],
    ),
)

if add_languages('cpp', required: false, native: false)
    test(
        'headers-cpp',
        executable(
            'headers-cpp',
            'headers.cpp',
            cpp_args: header_args,
            dependencies: [pstrhttp_dep],
        ),
    )
endif
