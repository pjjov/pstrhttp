# AGENTS.md

Guidance for coding agents working on pstrhttp. Keep it current: when a
convention or invariant changes, update this file in the same commit.

## Project

pstrhttp is a C11 HTTP server framework built on pstring, libiter,
allocator_t and cpolyfill. The public API is a node tree (root, groups,
routes) built once in an initialization callback, a request pipeline of
BEFORE/handler/AFTER/ERROR steps, and pluggable backends (libmicrohttpd,
FastCGI, a built-in HTTP/1.1 server and an in-process test
backend).

The public header [include/pstring/http.h](include/pstring/http.h) is the
specification. Its comments are the contract: when behaviour and header
disagree, fix one of them and say which in the commit message.

## Layout

```
include/pstring/http.h          public API (backend-agnostic)
include/pstring/http/<name>.h   backend options and native handles
                                (microhttpd, fastcgi)
include/pstring/http/json.h     JSON helpers over pstring-serde (optional)
include/pstring/http/template.h HTML templates over pstring-template (optional)
include/pstring/http/view.h     values answered as HTML or JSON (with JSON)
src/core/                       the tree, routing and the life of an exchange
  server.{c,h}                  lifecycle, backend selection, log, sticky errors
  tree.{c,h}                    builders, hooks, keyed values, destructors
  path.{c,h}                    pattern checks, request path normalization
  router.{c,h}                  route compilation and matching
  ctx.{c,h}                     the context: accessors, values, request IDs, log
  pool.c                        pool of contexts and their arenas
  exchange.c                    exchange begin/body/done, held contexts
  pipeline.{c,h}                resumable pipeline, errors, suspend/resume,
                                worker offload, cancellation
  worker.{c,h}                  worker pool (`opt.workers` threads, `channel`)
src/http/                       what handlers use
  request.{c,h}                 request accessors, query and cookie parsers
  response.{c,h}                status, headers, body, redirects, cookies
  file.{c,h}                    send_fd/send_file: validators, conditionals,
                                ranges
  mime.c, date.c                content types by extension, HTTP dates
  accept.h                      lists with qualities (`Accept`), inline
  static.c                      static file trees (dotfiles, symlinks, index)
  stream.{c,h}                  streamed responses: queue, back-pressure,
                                SSE, sleep/kick handshake with the backend
  json.c                        built only with the `json` option
  view.c                        views: the format from `Accept` or the query,
                                and the hooks that render; built with `json`
  template.c                    template sets, layouts, rendering, htmx; built
                                only with the `template` option
src/middleware/                 built-in hooks; what the core calls itself is in
                                middleware.h
  headers.c                     security headers, `secure_equal`
  proxy.c                       client address and scheme from trusted proxies
  ratelimit.c, cors.c           rate limits, CORS
  compress.c                    gzip, a step of the pipeline after AFTER hooks;
                                needs the `compression` option (zlib)
src/ws/                         WebSockets
  ws.{c,h}                      send queue and public API
  handshake.c                   handshake checks, hand-over of the socket
  loop.c                        the per-server WebSocket thread (poller, ping,
                                close handshake, shutdown)
src/proto/                      parsers without I/O, each one fuzzed
  syntax.h                      slices, ASCII case, tokens, lists, numbers and
                                escapes, inline (the parsers share them)
  h1.{c,h}                      strict HTTP/1.1 request head and chunked bodies
  fcgi.{c,h}                    FastCGI records, CGI variables -> request
  multipart.{c,h}               streaming multipart/form-data parser
  wsframe.{c,h}                 RFC 6455 frame parser, SHA-1 and handshake
                                accept key
src/backend/
  backend.h                     private backend vtable and backend -> core calls
  dispatch.c                    in-process tests
  microhttpd.c                  libmicrohttpd >= 1.0
  http1.c                       built-in HTTP/1.1 server on loop.c
  fastcgi.c                     FastCGI responder on loop.c
  loop.{c,h}                    event loop shared by the backends that speak a
                                protocol themselves: threads, limits, shutdown;
                                a `pstrhttp__wire` adds the protocol
  conn.c, accept.c              its connections (a state machine) and accepting
  net.{c,h}                     listening socket and address helpers
tests/main.c, tests/tests.h     test runner; one `<file>_tests[]` per suite
tests/server.c                  backend tests, run against every network backend
tests/http1.c                   what only the built-in server does
tests/fastcgi.c                 the FastCGI backend, record by record
tests/client.{c,h}              blocking HTTP client for the backend tests
tests/gateway.{c,h}             HTTP -> FastCGI gateway, so the FastCGI backend
                                runs tests/server.c too
tests/<area>.c                  unit tests, linked against private symbols
tests/headers.{c,cpp}           public headers compile as C and C++
fuzz/<parser>.c, fuzz/corpus/   libFuzzer targets and seed inputs
tests/symbols.py                exported symbols == declarations in the headers
examples/                       programs on the public API only; smoke.py runs
                                each one, sends requests and stops it
bench/bench.c                   throughput of the backends and of dispatch
tools/check-install.sh          installs a build, compiles against it
docs/reference/, docs/manual/   generated from the headers by docs/generate.sh
subprojects/*.wrap              pinned dependency versions
```

## Build and test

```sh
meson setup build                     # once
meson compile -C build
meson test -C build --print-errorlogs
meson setup build-asan -Db_sanitize=address,undefined   # memory checks
meson setup build-tsan -Db_sanitize=thread --wrap-mode=forcefallback \
    -Dmicrohttpd=disabled                               # threading checks
CC=clang meson setup build-fuzz -Dfuzz=true -Dtests=false \
    -Ddefault_library=static -Db_lundef=false -Db_sanitize=address,undefined
./build-fuzz/fuzz/fuzz-multipart -max_total_time=120 fuzz/corpus/multipart
```

The test runner isolates tests in child processes, which hides leaks. Run
`./build-asan/tests/pstrhttp-tests --no-isolate [SUITE]` to have them reported.

TSan only understands libraries built with it: with installed
dependencies it reports races that don't exist, hence the wraps.

Fuzz targets compile the parser they test directly (coverage only where
it matters) and check a property besides not crashing: the multipart one
parses each input whole and in chunks and compares the events. Run a
target after changing its parser; add crashing inputs to the corpus.

Benchmark performance changes in a release build (`--buildtype=release
-Dbenchmarks=true`, then `./build/bench/pstrhttp-bench --help`), several
runs of each side: `hello` over loopback varies by about 5%. `dispatch`
shows contention that sockets hide.

`--wrap-mode=forcefallback` may leave an untracked
`subprojects/xxhash.wrap`; don't commit it.

Backends, JSON, templates and compression are meson features (`-Dmicrohttpd=enabled`,
`-Dfastcgi=disabled`, `-Dhttp1=disabled`, `-Djson=`, `-Dtemplate=`,
`-Dcompression=`). Backend options structs
start with `enum pstrhttp_backend backend;`, which `pstrhttp_open` checks.
Tests that need a backend skip (`pf_test_skip`, exit 77) when it isn't
built. Backend tests (`tests/server.c`) run a real server on
127.0.0.1, port 0, against a minimal blocking cpolyfill socket client.
Each is listed once in `TESTS` and runs per backend: behaviour they all
must share belongs there, not in a backend's own file. They finish
suspended exchanges from the test thread, so they stay deterministic. Tests link `pstrhttp_internal_dep`, a static copy of the
library's objects, so they can call `pstrhttp__*` functions; add new test files to
`tests/meson.build` and their suite to `tests/main.c`. Use `test_build`
(tests/helpers.c) to build a server without a backend. Compare pointers
with `PF_ASSERT_ALWAYS(a == b)` or `PF_ASSERT_ALWAYS_NULL`:
`PF_ASSERT_ALWAYS_EQ` warns on `void *`.
Run `clang-format -i` on touched C files; the style is in `.clang-format`.

## Conventions

- C11 with GNU/Clang extensions allowed only through cpolyfill or libiter
  macros. Use cpolyfill (`pf_*`) for threads, sockets, polling, time and
  files, never POSIX or Win32 directly in core code.
- Public names: `pstrhttp_*` functions, `PSTRHTTP_*` constants, camelCase
  struct fields. Private cross-file names: `pstrhttp__*`. File-local: `static`.
- Errors: functions return `0` or a positive errno code. Pointer-returning
  functions return NULL and set errno. Handlers and hooks return
  `enum pstrhttp_result` or a negative errno. Never `abort` or `longjmp`
  across user code.
- Builder functions record errors in the server (sticky error) and log a
  message naming the call and path; they never crash on a NULL node.
  Builders outside tree.c start with `pstrhttp__usable` and report with
  `pstrhttp__fail_at`, like the others.
- Built-in middleware adds hooks with `pstrhttp__use(node, phase, fn,
  data, call)`; the hook reads its settings from `ctx->hookData`, set by
  the pipeline for the hook that is running. State that must be freed
  with the server is attached as a keyed value with a destructor.
- Strings are `pstring_t`. Request data handed to users is a slice valid
  until the end of the exchange; anything kept longer is copied.
- Containers are libiter (`vec`, `dict`, `btree`, `list`, `channel`, `mpsc`,
  `spsc`). No libiter type may appear in a public header.
- Per-exchange memory comes from the context arena (`allocator_arena.h`):
  use `pstrhttp__ctx_arena(ctx)`. Freeing or resizing the newest allocation
  reuses its room, so sizes passed to `deallocate` must be exact. The
  server allocator is only for objects that outlive an exchange.
- Containers keyed by what clients send hash with `iter_siphash` and a
  random key, never `iter_hash_bytes` or `iter_hash_str`.
- Tests print diagnostics with `pf_test_log`, not to `stderr`.
- Allocations go through allocator_t (`zallocate`, `deallocate` with the
  size). A NULL `allocator_t *` is not usable: default to
  `standard_allocator` from `<allocator_std.h>`.
- Exported functions are marked `PSTR_API`; everything else is hidden.
- Every source file starts with the project license block and SPDX lines,
  copied from an existing file.

## Documentation

`docs/generate.sh` runs `nanodoc` on the public headers and writes
`docs/reference/*.md` and `docs/manual/*.3`. Never edit those by hand: change
the header, then run the script and commit the pages with it.

- `/** ... */` goes directly before a declaration, `/**< ... */` after a
  member on the same line. Other comments don't reach the pages.
- `Module:` is the overview of a header, `Group:` starts a section, and
  `Name:` documents something that isn't a declaration (`Path syntax`).
- `Errors:` takes one line; quote the value (`Errors: "..."`) if it needs more.
- The text is Markdown: put blank lines around lists.
- A new header needs a page in the README; `meson.build` installs its manual
  page along with it.

## Invariants

- The node tree, routing tables and keyed values are immutable after
  `pstrhttp_open` returns. Request-time code reads them without locks.
- A context is used by one thread at a time. Ownership moves between
  threads only through `channel`/`mpsc` handoff, never by sharing.
- The backend <-> core exchange contract (begin, run, body, done) is
  described at the end of `src/backend/backend.h`; `ctx->backend` is the backend
  that owns the connection, which may differ from `srv->backend`
  (`pstrhttp_dispatch` works on any server).
- `pstrhttp_resume`, `pstrhttp_stop`, `pstrhttp_stream_write` and
  `pstrhttp_ws_send` are callable from any thread; everything else on a
  context runs on the thread that currently owns it.
- With workers, hooks and handlers run on workers, but `send` and
  `exchange_body` always run on the backend thread that owns the
  connection: the pipeline yields back (`unpark`) before either.
  Workers never wait on the work channel or the backend, so a full
  channel can't deadlock.
- A suspended context belongs to the user until `pstrhttp_resume`, even
  after shutdown cancelled it (`pstrhttp__exchange_cancel`): it is never
  freed before that resume, and `pstrhttp_close` waits for it.
- A context with a stream lives until both the backend's
  `exchange_done` and `pstrhttp_stream_end` (two references, see
  `src/http/stream.c`). A backend parks the connection before the stream goes
  to sleep, and `kick` only ever hits a sleeping (parked) one. Shutdown
  closes streams with atomics only and never calls user code under a
  backend lock.
- WebSocket connections live on one loop thread per server
  (`src/ws/loop.c`): every `pstrhttp_ws_vt` callback runs there. A backend's
  `upgrade` writes the 101 and calls `pstrhttp__ws_attach`; the loop
  ends the exchange after `open` and calls the backend's `release`
  exactly once, from that thread. Other threads only queue frames under
  the connection's lock and schedule it; a connection is freed only by
  the loop, after `close` returned.
- A connection of the built-in servers (http1, fastcgi) belongs to one loop thread
  (`src/backend/conn.c`). Other threads only `post` it to the loop's
  mailbox, and only while it waits for that (parked, asleep, or with the
  WebSocket thread), so it is never posted twice. Such a connection can
  only be closed after `pstrhttp__exchange_cancel` or
  `pstrhttp__stream_close` succeeded (`detach`).
- Private headers are included by their path under `src/`
  (`"core/ctx.h"`). Each part has its own; include the ones a file uses.
  `private.h` and `loop_private.h` are only for the files next to them.
- What a protocol looks like on the wire stays in its `pstrhttp__wire`;
  states and timers stay in conn.c, threads and shutdown in loop.c, connection
  limits in accept.c.
- `pstrwrap` with length 0 means `strlen`: wrap bytes from the network
  with `pstrhttp__slice`.
- Compare protocol names with `pstrhttp__same` or `pstrhttp__casecmp`
  (ASCII), never `pstrcaseequal`, which folds Unicode. Character tests
  and other syntax used by several parsers belong in `src/proto/syntax.h`, which
  stays inline so a fuzz target still compiles one parser.
- The HTTP/1.1 parser refuses anything two implementations could read
  differently (request smuggling); don't relax it for a client.
- `pstrhttp_stop` only touches lock-free atomics and the backend's
  async-signal-safe wake.
- Core code never includes a backend library header. Backend-specific
  code lives in `src/backend/<name>.c` and `include/pstring/http/<name>.h`.
- Parsers (request line, chunked bodies, headers, FastCGI records and
  variables, query, cookies, multipart, WebSocket frames, paths) treat input as hostile: bounded, no recursion, and each
  has a unit test for malformed input.

## Git

- Commit as you go: one logical change per commit, with the build and
  tests passing.
- Conventional Commits subject line only (`feat(router): add radix tree`,
  `fix:`, `test:`, `build:`, `docs:`, `refactor:`, `chore:`). No body and
  no `Co-Authored-By` or other trailers.

- Don't commit `CLAUDE.md`; it holds local roadmap notes and is ignored.
- Don't commit build directories or `compile_commands.json`.
