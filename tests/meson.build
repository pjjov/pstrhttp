# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

header_args = serde_dep.found() ? ['-DPSTRHTTP_TEST_JSON'] : []
if template_dep.found()
    header_args += '-DPSTRHTTP_TEST_TEMPLATE'
endif

unit_sources = []
unit_args = []
if serde_dep.found()
    unit_sources += ['json.c', 'view.c']
    unit_args += '-DPSTRHTTP_TEST_JSON'
endif
if template_dep.found()
    unit_sources += 'template.c'
    unit_args += '-DPSTRHTTP_TEST_TEMPLATE'
endif
if http1_enabled
    unit_sources += ['h1.c', 'http1.c']
endif
if fastcgi_enabled
    unit_sources += ['fastcgi.c', 'fcgi.c']
    # The gateway in front of it parses HTTP with the library's parser.
    if http1_enabled
        unit_sources += 'gateway.c'
        unit_args += '-DGATEWAY'
    endif
endif

tests = executable(
    'pstrhttp-tests',
    unit_sources,
    'main.c',
    'client.c',
    'compress.c',
    'file.c',
    'helpers.c',
    'lifecycle.c',
    'multipart.c',
    'path.c',
    'pipeline.c',
    'request.c',
    'response.c',
    'router.c',
    'security.c',
    'server.c',
    'static.c',
    'stream.c',
    'syntax.c',
    'tree.c',
    'worker.c',
    'wsframe.c',
    'ws.c',
    c_args: unit_args,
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

# The exported symbols are the ones the installed headers declare.
# Sanitizers add some of their own.
sanitize = '@0@'.format(get_option('b_sanitize'))
python = import('python').find_installation(required: false)
nm = find_program('nm', required: false)
if (
    host_machine.system() == 'linux'
    and get_option('default_library') != 'static'
    and python.found()
    and nm.found()
    and sanitize in ['none', '', '[]']
)
    test(
        'symbols',
        python,
        args: [
            files('symbols.py'),
            nm,
            get_option('default_library') == 'both' ? lib.get_shared_lib() : lib,
            public_headers,
        ],
    )
endif
