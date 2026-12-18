# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0

src = files(
    'backend/dispatch.c',
    'backend/net.c',
    'backend/stub.c',
    'ctx.c',
    'file.c',
    'multipart.c',
    'path.c',
    'pipeline.c',
    'pstrhttp.c',
    'request.c',
    'response.c',
    'router.c',
    'security.c',
    'static.c',
    'stream.c',
    'tree.c',
    'worker.c',
    'ws.c',
    'wsframe.c',
)

if microhttpd_dep.found()
    src += files('backend/microhttpd.c')
endif

if lws_dep.found()
    src += files('backend/lws.c')
endif

if fastcgi_dep.found()
    src += files('backend/fastcgi.c')
endif

if http1_enabled
    src += files('backend/http1.c', 'backend/loop.c', 'h1.c')
endif

lib_deps = core_deps + backend_deps

if serde_dep.found()
    src += files('json.c')
    lib_deps += serde_dep
endif

# Only functions marked with PSTR_API are exported.
lib_args = backend_args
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
    compile_args: backend_args,
)
