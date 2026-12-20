# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

# Run with: meson test -C build --benchmark -v
# or ./build/bench/pstrhttp-bench --help
# in a build with --buildtype=release and no sanitizers.

bench_exe = executable(
    'pstrhttp-bench',
    'bench.c',
    dependencies: [pstrhttp_dep, cpolyfill_dep],
    install: false,
)

benchmark('http', bench_exe, timeout: 600)
