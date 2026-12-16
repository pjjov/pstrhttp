# pstrhttp -- Pstring wrapper for HTTP servers
#
# Copyright 2025-2026 Предраг Јовановић
# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

project(
    'pstrhttp',
    'c',
    version: '0.1.0',
    license: 'Apache-2.0',
    license_files: ['LICENSE'],
    meson_version: '>= 1.1.0',
    default_options: ['c_std=c11', 'warning_level=3'],
)

soversion = '0'

cc = meson.get_compiler('c')
inc = include_directories('include')

# Core dependencies, minimum versions follow subprojects/*.wrap
allocator_dep = dependency('allocator_t', version: '>= 1.2.2')
cpolyfill_dep = dependency('cpolyfill', version: '>= 2.1.0')
libiter_dep = dependency('libiter', version: '>= 3.0.0')
pstring_dep = dependency('pstring', version: '>= 2.0.0')

core_deps = [allocator_dep, cpolyfill_dep, libiter_dep, pstring_dep]

# Optional JSON helpers
serde_dep = dependency(
    'pstring-serde',
    version: '>= 2.0.0',
    required: get_option('json'),
)

# Backends
microhttpd_dep = dependency(
    'libmicrohttpd',
    version: '>= 1.0.0',
    required: get_option('microhttpd'),
)

lws_dep = dependency(
    'libwebsockets',
    version: '>= 4.0.0',
    required: get_option('lws'),
)

fastcgi_dep = dependency('fcgi', required: false)
if not fastcgi_dep.found()
    fastcgi_dep = cc.find_library(
        'fcgi',
        has_headers: ['fcgiapp.h'],
        required: get_option('fastcgi'),
    )
endif

backends = {
    'microhttpd': microhttpd_dep,
    'lws': lws_dep,
    'fastcgi': fastcgi_dep,
}

backend_deps = []
backend_args = []
backend_headers = []
foreach name, dep : backends
    if dep.found()
        backend_deps += dep
        backend_args += '-DPSTRHTTP_HAS_' + name.to_upper()
        backend_headers += 'include/pstring/http/' + name + '.h'
    endif
endforeach

http1_enabled = get_option('http1').allowed()
if http1_enabled
    backend_args += '-DPSTRHTTP_HAS_HTTP1'
endif

if backend_deps.length() == 0 and not http1_enabled
    error('No HTTP backend selected, enable at least one backend option.')
endif

subdir('src')

pstrhttp_dep = declare_dependency(
    link_with: lib,
    include_directories: inc,
    dependencies: [allocator_dep, pstring_dep] + (serde_dep.found() ? [serde_dep] : []),
)

meson.override_dependency('pstrhttp', pstrhttp_dep)

install_headers('include/pstring/http.h', subdir: 'pstring')

extra_headers = backend_headers
if serde_dep.found()
    extra_headers += 'include/pstring/http/json.h'
endif
install_headers(extra_headers, subdir: 'pstring/http')

# Dependencies from wraps don't install .pc files, and requiring one that
# doesn't exist would make pkg-config fail.
pkg_requires = []
foreach dep : [allocator_dep, pstring_dep, serde_dep]
    if dep.found() and dep.type_name() == 'pkgconfig'
        pkg_requires += dep.name()
    endif
endforeach

pkg = import('pkgconfig')
pkg.generate(
    lib,
    name: 'pstrhttp',
    description: 'Pstring wrapper for HTTP servers',
    requires: pkg_requires,
)

if get_option('tests')
    subdir('tests')
endif

if get_option('fuzz')
    subdir('fuzz')
endif

summary(
    {
        'libmicrohttpd': microhttpd_dep.found(),
        'libwebsockets': lws_dep.found(),
        'FastCGI': fastcgi_dep.found(),
        'HTTP/1.1': http1_enabled,
    },
    section: 'Backends',
    bool_yn: true,
)

summary({'JSON (pstring-serde)': serde_dep.found()}, section: 'Features', bool_yn: true)
