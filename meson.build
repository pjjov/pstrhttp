# pstrhttp -- Pstring wrapper for HTTP servers
#
# Copyright 2025-2026 Предраг Јовановић
# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

project(
    'pstrhttp',
    'c',
    version: '2.0.0',
    license: 'Apache-2.0',
    license_files: ['LICENSE'],
    meson_version: '>= 1.1.0',
    default_options: ['c_std=c11', 'warning_level=3'],
)

# The ABI only breaks with the major version.
soversion = meson.project_version().split('.')[0]

cc = meson.get_compiler('c')
inc = include_directories('include')

# Core dependencies, minimum versions follow subprojects/*.wrap
allocator_dep = dependency('allocator_t', version: '>= 1.4.0')
cpolyfill_dep = dependency('cpolyfill', version: '>= 2.4.0')
libiter_dep = dependency('libiter', version: '>= 3.1.0')
pstring_dep = dependency('pstring', version: '>= 2.2.1')

core_deps = [allocator_dep, cpolyfill_dep, libiter_dep, pstring_dep]

# Optional JSON helpers
serde_dep = dependency(
    'pstring-serde',
    version: '>= 2.1.0',
    required: get_option('json'),
)

# Optional HTML templates
template_dep = dependency(
    'pstring-template',
    version: '>= 2.2.0',
    required: get_option('template'),
)
if template_dep.found() and not serde_dep.found()
    if get_option('template').enabled()
        error('The template option needs pstring-serde, enable json.')
    endif
    template_dep = dependency('', required: false)
endif

# Optional compression of responses
zlib_dep = dependency('zlib', required: get_option('compression'))
feature_args = zlib_dep.found() ? ['-DPSTRHTTP_HAS_ZLIB'] : []
if template_dep.found()
    feature_args += '-DPSTRHTTP_HAS_TEMPLATE'
endif

# Backends
microhttpd_dep = dependency(
    'libmicrohttpd',
    version: '>= 1.0.0',
    required: get_option('microhttpd'),
)

backends = {
    'microhttpd': microhttpd_dep,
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

fastcgi_enabled = get_option('fastcgi').allowed()
if fastcgi_enabled
    backend_args += '-DPSTRHTTP_HAS_FASTCGI'
    backend_headers += 'include/pstring/http/fastcgi.h'
endif

if backend_deps.length() == 0 and not http1_enabled and not fastcgi_enabled
    error('No HTTP backend selected, enable at least one backend option.')
endif

subdir('src')

pstrhttp_dep = declare_dependency(
    link_with: lib,
    include_directories: inc,
    dependencies: [allocator_dep, pstring_dep] + (serde_dep.found() ? [serde_dep] : [])
        + (template_dep.found() ? [template_dep] : []),
)

meson.override_dependency('pstrhttp', pstrhttp_dep)

install_headers('include/pstring/http.h', subdir: 'pstring')

extra_headers = backend_headers
if serde_dep.found()
    extra_headers += 'include/pstring/http/json.h'
    extra_headers += 'include/pstring/http/view.h'
endif
if template_dep.found()
    extra_headers += 'include/pstring/http/template.h'
endif
install_headers(extra_headers, subdir: 'pstring/http')
public_headers = files(['include/pstring/http.h'] + extra_headers)

# One page per installed header, see docs/generate.sh
install_man('docs/manual/pstring-http.3')
foreach header : extra_headers
    name = header.split('/')[-1].replace('.h', '')
    install_man('docs/manual/pstring-http-' + name + '.3')
endforeach

# Dependencies from wraps don't install .pc files, and requiring one that
# doesn't exist would make pkg-config fail.
pkg_requires = []
foreach dep : [allocator_dep, pstring_dep, serde_dep, template_dep]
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

if get_option('examples')
    subdir('examples')
endif

if get_option('benchmarks')
    subdir('bench')
endif

if get_option('fuzz')
    subdir('fuzz')
endif

summary(
    {
        'libmicrohttpd': microhttpd_dep.found(),
        'FastCGI': fastcgi_enabled,
        'HTTP/1.1': http1_enabled,
    },
    section: 'Backends',
    bool_yn: true,
)

summary(
    {
        'JSON (pstring-serde)': serde_dep.found(),
        'Templates (pstring-template)': template_dep.found(),
        'Compression (zlib)': zlib_dep.found(),
    },
    section: 'Features',
    bool_yn: true,
)
