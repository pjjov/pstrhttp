# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

# The examples are built as a user would build them: with nothing but the
# public headers. cpolyfill gives them threads and a portable Ctrl+C.

examples = {
    'hello': true,
    'files': true,
    'chat': true,
    'events': true,
    'notes': serde_dep.found(),
    'todo': template_dep.found(),
}

# Streams and WebSockets need a server of its own, not a FastCGI gateway.
examples_backend = http1_enabled or microhttpd_dep.found()

# Each one is started, sent requests and told to stop.
python = import('python').find_installation(required: false)

# `hello` stops from a signal handler. TSan can run one while its own locks
# are held, and then deadlocks on the atomics in `pstrhttp_stop`.
tsan = '@0@'.format(get_option('b_sanitize')).contains('thread')

foreach name, wanted : examples
    if wanted
        exe = executable(
            name,
            name + '.c',
            dependencies: [pstrhttp_dep, cpolyfill_dep],
            install: false,
        )
        if (
            python.found()
            and examples_backend
            and host_machine.system() != 'windows'
            and not meson.is_cross_build()
            and not (tsan and name == 'hello')
        )
            test(
                name,
                python,
                args: [files('smoke.py'), name, exe],
                suite: 'examples',
            )
        endif
    endif
endforeach
