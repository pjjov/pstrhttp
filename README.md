<!--
    pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
-->

# pstrhttp - HTTP server framework for C

**pstrhttp** builds HTTP servers out of routes, groups and hooks, the way
web frameworks in other languages do. The same application runs on a
built-in HTTP/1.1 server, on libmicrohttpd, behind a web server over
FastCGI, or in process for tests.

```c
#include <pstring/http.h>
#include <pstring/transform.h>
#include <stdio.h>

static int hello(pstrhttp_ctx_t *ctx) {
    const pstring_t *name = pstrhttp_param(ctx, "name");
    pstring_t *body = pstrhttp_res_body(ctx);

    if (pstrcats(body, "Hello, ", 0) || pstrcat(body, name))
        return pstrhttp_throw(ctx, 500, "Out of memory");
    return PSTRHTTP_NEXT;
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/hello/:name", hello);
    return 0;
}

int main(void) {
    struct pstrhttp_opt opt = { .port = 8080, .init = init };
    pstrhttp_t *server = pstrhttp_open(&opt);

    if (!server) {
        perror("pstrhttp_open");
        return 1;
    }
    pstrhttp_run(server); /* Until `pstrhttp_stop` */
    pstrhttp_close(server);
    return 0;
}
```

## Features

- **Routing:** path parameters, `*rest` captures, groups and reusable
  modules. Conflicting routes are found when the server starts.
- **Pipeline:** hooks before, after and on errors, attached to any part of
  the tree. Configuration and dependencies are values with typed keys that
  the tree inherits, checked when the server starts.
- **Bodies:** buffered, streamed or `multipart/form-data`, with limits per
  route. JSON to and from C structs through `pstring-serde`.
- **HTML:** pages, layouts and fragments from templates, through
  `pstring-template`. The same page is sent whole to a browser and without its
  layout to htmx.
- **Views:** one route answers with a page or with JSON, as the client asks.
- **Responses:** files with ranges and conditional requests, directory
  trees, streams with back-pressure, Server-Sent Events, gzip compression.
- **Asynchronous work:** any step can suspend its exchange and have another
  thread resume it. A worker pool runs handlers that block. Cleanup can be
  deferred to the end of an exchange, also when the client leaves early.
- **WebSockets:** RFC 6455, with limits, keep-alive and a clean close.
- **Security:** CORS, security headers, rate limits, bearer tokens,
  trusted proxies, and parsers that are strict and fuzzed.
- **Operation:** graceful shutdown with a timeout, from a signal handler if
  you like; request IDs and a log callback; pluggable allocators.

## Backends

| | Built-in HTTP/1.1 | libmicrohttpd | FastCGI | `pstrhttp_dispatch` |
| --- | --- | --- | --- | --- |
| Use it | directly or behind a proxy | directly | behind nginx, Apache, ... | in tests |
| Needs | nothing | libmicrohttpd 1.0 | a web server | nothing |
| TLS | no, use a proxy | yes | the web server's | - |
| WebSockets | yes | yes | no | no |
| Notices clients that leave while suspended | yes | no | yes | - |

By default the built-in server is used, or libmicrohttpd if `opt.tls` is
set. Set `opt.backend` to choose.

## Building

pstrhttp needs Meson and a C11 compiler. [allocator_t], [cpolyfill],
[libiter] and [pstring] are downloaded if they aren't installed.

```sh
meson setup build
meson compile -C build
meson test -C build
meson install -C build
```

| Option | Default | |
| --- | --- | --- |
| `http1` | enabled | The built-in HTTP/1.1 server |
| `fastcgi` | enabled | The FastCGI backend |
| `microhttpd` | auto | The libmicrohttpd backend |
| `json` | auto | JSON helpers and views, `<pstring/http/json.h>` and `view.h` |
| `template` | auto | HTML templates, `<pstring/http/template.h>`, needs `json` |
| `compression` | auto | `pstrhttp_use_compression`, needs zlib |
| `tests`, `examples` | true | Built and run by `meson test` |
| `benchmarks` | false | `build/bench/pstrhttp-bench` |
| `fuzz` | false | libFuzzer targets, needs clang |

Then build programs with `pkg-config --cflags --libs pstrhttp`, or in Meson
with `dependency('pstrhttp')`, which also works as a subproject.

## Examples

| Example | What it does | Shows |
| --- | --- | --- |
| [`hello.c`](./examples/hello.c) | Greets you | Routes, parameters, stopping on Ctrl+C |
| [`notes.c`](./examples/notes.c) | A JSON API | Modules, keyed values, guards, JSON, errors, workers |
| [`todo.c`](./examples/todo.c) | A to-do list | HTML templates, layouts, htmx, forms |
| [`files.c`](./examples/files.c) | Serves a directory and takes uploads | Static files, multipart bodies, redirects |
| [`chat.c`](./examples/chat.c) | A chat room | WebSockets, checking `Origin` |
| [`events.c`](./examples/events.c) | A clock | Server-Sent Events, streams fed by another thread |

```sh
./build/examples/hello 8080
```

## Testing your application

`pstrhttp_dispatch` runs a request through the whole pipeline without a
network:

```c
struct pstrhttp_request req = { .url = "/hello/you" };
struct pstrhttp_response res;

assert(pstrhttp_dispatch(server, &req, &res) == 0);
assert(res.status == 200);
pstrhttp_response_free(&res);
```

## Documentation

- [HTTP server framework](./docs/reference/pstring-http.md), start here
- [JSON bodies](./docs/reference/pstring-http-json.md)
- [HTML templates](./docs/reference/pstring-http-template.md)
- [Views, HTML or JSON](./docs/reference/pstring-http-view.md)
- [FastCGI backend](./docs/reference/pstring-http-fastcgi.md)
- [libmicrohttpd backend](./docs/reference/pstring-http-microhttpd.md)

The same pages are installed as manual pages (`man pstring-http`). They are
generated from the headers in [`include/pstring/`](./include/pstring) with
[nanodoc]. [AGENTS.md](./AGENTS.md) describes the code for contributors.

## License

Apache License 2.0. See the [LICENSE](./LICENSE) file.

[allocator_t]: https://github.com/pjjov/allocator_t
[cpolyfill]: https://github.com/pjjov/cpolyfill
[libiter]: https://github.com/pjjov/libiter
[nanodoc]: https://github.com/pjjov/nanodoc
[pstring]: https://github.com/pjjov/pstring
