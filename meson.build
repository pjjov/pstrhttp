# pstrhttp -- Pstring wrapper for libmicrohttpd
#
# Copyright 2025 Предраг Јовановић
# SPDX-FileCopyrightText: 2025 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

project('pstrhttp', 'c')

src = ['./src/pstrhttp.c']
inc = include_directories('./include/')

allocator_dep = dependency('allocator_t', required: true)
pstring_dep = dependency('pstring', required: true)
microhttpd_dep = dependency('libmicrohttpd', required: true)

lib = library(
    'pstrhttp',
    dependencies: [
        allocator_dep,
        pstring_dep,
        microhttpd_dep
    ],
    sources: src,
    include_directories: inc
)

pstrhttp_dep = declare_dependency(
    link_with: [lib],
    include_directories: inc
)

meson.override_dependency('pstrhttp', pstrhttp_dep)
