# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

# libFuzzer targets: each one compiles the parser it fuzzes with coverage,
# so the library doesn't need to be instrumented.
#
#   CC=clang meson setup build-fuzz -Dfuzz=true -Db_sanitize=address,undefined
#   ./build-fuzz/fuzz/fuzz-multipart fuzz/corpus/multipart

if cc.get_id() != 'clang'
    error('-Dfuzz=true needs clang (libFuzzer)')
endif

fuzz_args = ['-fsanitize=fuzzer']

executable(
    'fuzz-multipart',
    'multipart.c',
    '../src/proto/multipart.c',
    c_args: fuzz_args,
    link_args: fuzz_args,
    include_directories: [inc, include_directories('../src')],
    dependencies: core_deps,
)

executable(
    'fuzz-wsframe',
    'wsframe.c',
    '../src/proto/wsframe.c',
    c_args: fuzz_args,
    link_args: fuzz_args,
    include_directories: [inc, include_directories('../src')],
    dependencies: core_deps,
)

executable(
    'fuzz-h1',
    'h1.c',
    '../src/proto/h1.c',
    c_args: fuzz_args,
    link_args: fuzz_args,
    include_directories: [inc, include_directories('../src')],
    dependencies: core_deps,
)

executable(
    'fuzz-fcgi',
    'fcgi.c',
    '../src/proto/fcgi.c',
    c_args: fuzz_args,
    link_args: fuzz_args,
    include_directories: [inc, include_directories('../src')],
    dependencies: core_deps,
)
