# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

src = files(
    'backend/dispatch.c',
    'backend/net.c',
    'core/ctx.c',
    'core/exchange.c',
    'core/path.c',
    'core/pipeline.c',
    'core/pool.c',
    'core/router.c',
    'core/server.c',
    'core/tree.c',
    'core/worker.c',
    'http/date.c',
    'http/file.c',
    'http/mime.c',
    'http/request.c',
    'http/response.c',
    'http/static.c',
    'http/stream.c',
    'middleware/compress.c',
    'middleware/cors.c',
    'middleware/headers.c',
    'middleware/proxy.c',
    'middleware/ratelimit.c',
    'proto/multipart.c',
    'proto/wsframe.c',
    'ws/handshake.c',
    'ws/loop.c',
    'ws/ws.c',
)

if microhttpd_dep.found()
    src += files('backend/microhttpd.c')
endif

if fastcgi_enabled
    src += files('backend/fastcgi.c', 'proto/fcgi.c')
endif

if http1_enabled
    src += files('backend/http1.c', 'proto/h1.c')
endif

if fastcgi_enabled or http1_enabled
    src += files('backend/accept.c', 'backend/conn.c', 'backend/loop.c')
endif

lib_deps = core_deps + backend_deps

if zlib_dep.found()
    lib_deps += zlib_dep
endif

if serde_dep.found()
    src += files('http/json.c', 'http/view.c')
    lib_deps += serde_dep
endif

if template_dep.found()
    src += files('http/template.c')
    lib_deps += template_dep
endif

# Only functions marked with PSTR_API are exported.
lib_args = backend_args + feature_args
if host_machine.system() in ['windows', 'cygwin']
    if get_option('default_library') != 'static'
        lib_args += '-DPSTR_API=__declspec(dllexport)'
    endif
elif cc.has_function_attribute('visibility:default')
    lib_args += '-DPSTR_API=__attribute__((visibility("default")))'
endif

lib = library(
    'pstrhttp',
    src,
    c_args: lib_args,
    gnu_symbol_visibility: 'hidden',
    include_directories: [inc, include_directories('.')],
    dependencies: lib_deps,
    version: meson.project_version(),
    soversion: soversion,
    install: true,
)

# The tests call private functions too, so they link the same objects
# statically, where hidden visibility doesn't apply.
lib_internal = static_library(
    'pstrhttp-internal',
    objects: lib.extract_all_objects(recursive: false),
    dependencies: lib_deps,
)

pstrhttp_internal_dep = declare_dependency(
    link_with: lib_internal,
    include_directories: [inc, include_directories('.')],
    dependencies: lib_deps,
    compile_args: backend_args + feature_args,
)
