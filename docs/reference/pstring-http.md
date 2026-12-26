# HTTP server framework.

A server is a tree of nodes. The root node is created with the server,
groups add a path prefix, and routes are the leaves that handle requests.
Hooks and keyed values can be attached to any node and apply to all of
its descendants.

The tree is built once, inside the initialization callback passed to
[`pstrhttp_open`](#pstrhttp_open), and is read-only afterwards. Routing tables and value
lookups are compiled when the callback returns, so requests never take
a lock to read them.

Builder functions use sticky errors: the first failure is recorded in
the server, later builder calls do nothing, and [`pstrhttp_open`](#pstrhttp_open) fails
with that error. Their return values don't need to be checked.

Every request is processed through a context ([`pstrhttp_ctx_t`](#pstrhttp_ctx_t)), which
holds the request, the response under construction, per-request values
and an arena allocator. The context is used by one thread at a time
and stays valid until the response is sent.

Pipeline of a request matched to a route:

1. BEFORE hooks, from the root down to the route
2. the request body is read
3. the route handler
4. AFTER hooks, from the route up to the root

If a step fails, ERROR hooks run from the failing node up to the root,
then the AFTER hooks run. ERROR and AFTER hooks only run on the nodes
whose BEFORE hooks ran: when a BEFORE hook of a group fails or returns
`PSTRHTTP_END`, the hooks of the nodes below it are skipped. If an
AFTER hook fails, ERROR hooks run from its node up, then the remaining
AFTER hooks; a second failure is rendered without ERROR hooks.

Hooks on the root also run for requests that match no route
([`pstrhttp_route_of`](#pstrhttp_route_of) returns NULL), so CORS preflights, logging and
custom 404 pages work. Unmatched requests fail with 404, or 405 with
an `Allow` header, and invalid ones with 400, after the root's BEFORE
hooks.

Unless stated otherwise, functions return `0` on success or a positive
errno code on failure, and strings returned by accessors are slices
valid until the end of the exchange.

- [`pstrhttp_t`](#pstrhttp_t) — Server, see `pstrhttp_open`.
- [`pstrhttp_node_t`](#pstrhttp_node_t) — Node of the tree: the root, a group or a route.
- [`pstrhttp_ctx_t`](#pstrhttp_ctx_t) — Context of one HTTP exchange.
- [`pstrhttp_stream_t`](#pstrhttp_stream_t) — Streamed response, see `pstrhttp_stream`.
- [`pstrhttp_ws_t`](#pstrhttp_ws_t) — WebSocket connection, see `pstrhttp_ws`.
- [`pstrhttp_method`](#pstrhttp_method) — Request methods.
- [`pstrhttp_result`](#pstrhttp_result) — Results returned by handlers and hooks.
- [`pstrhttp_phase`](#pstrhttp_phase) — Points of the pipeline where hooks are attached.
- [`pstrhttp_backend`](#pstrhttp_backend) — HTTP backend implementations.
- [`pstrhttp_has_backend`](#pstrhttp_has_backend) — Returns non-zero if `backend` was built into this library.
- [`pstrhttp_opt_flags`](#pstrhttp_opt_flags) — Flags for `struct pstrhttp_opt`.
- [`pstrhttp_log_level`](#pstrhttp_log_level) — Log levels for `pstrhttp_log_fn`.
- [`pstrhttp_fn`](#pstrhttp_fn) — Route handler and hook.
- [`pstrhttp_init_fn`](#pstrhttp_init_fn) — Initialization callback.
- [`pstrhttp_free_fn`](#pstrhttp_free_fn) — Destructor for values given to `pstrhttp_set` and `pstrhttp_defer`.
- [`pstrhttp_log_fn`](#pstrhttp_log_fn) — Log sink.
- [`pstrhttp_data_fn`](#pstrhttp_data_fn) — Receives a streamed request body in chunks.
- [`pstrhttp_part`](#pstrhttp_part) — One part of a `multipart/form-data` body.
- [`pstrhttp_part_fn`](#pstrhttp_part_fn) — Receives a `multipart/form-data` body in chunks.
- [`pstrhttp_limits`](#pstrhttp_limits) — Resource limits.
- [`pstrhttp_tls`](#pstrhttp_tls) — TLS settings.
- [`pstrhttp_opt`](#pstrhttp_opt) — Server creation options.
- [`pstrhttp_open`](#pstrhttp_open) — Creates a server, runs the initialization callback, compiles the routes and binds the listening socket.
- [`pstrhttp_run`](#pstrhttp_run) — Serves requests on the calling thread until `pstrhttp_stop`.
- [`pstrhttp_start`](#pstrhttp_start) — Serves requests on background threads and returns immediately.
- [`pstrhttp_stop`](#pstrhttp_stop) — Stops accepting connections and lets exchanges in progress finish for up to `timeoutMs`, then cancels the rest: suspended exchanges are aborted (`pstrhttp_aborted`) and their connections closed without a response.
- [`pstrhttp_close`](#pstrhttp_close) — Stops the server if needed and waits for it, calls the destructors of attached values and frees the server.
- [`pstrhttp_port`](#pstrhttp_port) — Returns the bound port, useful with `port == 0`.
- [`pstrhttp_root`](#pstrhttp_root) — Returns the root node.
- [`pstrhttp_fail`](#pstrhttp_fail) — Makes `pstrhttp_open` fail with `error`, an errno code, and logs the message.
- [`Path syntax`](#path-syntax) — Paths of groups and routes follow these rules:
- [`pstrhttp_group`](#pstrhttp_group) — Adds a group of routes under `prefix` (may be "" or NULL).
- [`pstrhttp_mount`](#pstrhttp_mount) — Adds a group under `prefix` and runs `init` on it.
- [`pstrhttp_route`](#pstrhttp_route) — Adds a route that handles `methods` (a `pstrhttp_method` mask) at `path`.
- [`pstrhttp_route_def`](#pstrhttp_route_def) — Route definition for `pstrhttp_routes`.
- [`pstrhttp_routes`](#pstrhttp_routes) — Adds every route of a table that ends with a zeroed entry.
- [`pstrhttp_name`](#pstrhttp_name) — Names a node, for logs, errors and `pstrhttp_route_name`.
- [`pstrhttp_use`](#pstrhttp_use) — Attaches a hook to a node, applying to it and all its descendants.
- [`pstrhttp_body_limit`](#pstrhttp_body_limit) — Sets the largest buffered request body for `node` and its descendants.
- [`pstrhttp_body_stream`](#pstrhttp_body_stream) — Makes a route stream its request body to `fn` instead of buffering it, up to `limit` bytes in total.
- [`pstrhttp_body_multipart`](#pstrhttp_body_multipart) — Makes a route parse `multipart/form-data` bodies into `fn`, up to `limit` bytes in total.
- [`pstrhttp_file_flags`](#pstrhttp_file_flags) — Flags for `pstrhttp_static` and `pstrhttp_send_file`.
- [`pstrhttp_static`](#pstrhttp_static) — Serves files from `dir` under `prefix` for GET and HEAD, like `pstrhttp_send_file`.
- [`pstrhttp_key_t`](#pstrhttp_key_t) — A key is identified by its address, so keys from different libraries never collide and a misspelled key doesn't compile.
- [`PSTRHTTP_KEY`](#pstrhttp_key) — Defines a key: `PSTRHTTP_KEY(static, DB_KEY, "db");`
- [`pstrhttp_set`](#pstrhttp_set) — Attaches a value to a node and its descendants, replacing a value set on the same node (whose `free` is called).
- [`pstrhttp_require`](#pstrhttp_require) — Declares that requests reaching `node` use `key`.
- [`pstrhttp_lookup`](#pstrhttp_lookup) — Finds a value, searching from `node` up to the root.
- [`pstrhttp_node_path`](#pstrhttp_node_path) — Adds the full path pattern of `node` to the end of `out`: the prefixes of the nodes above it and its own, joined with `/` (`/api/users/:id`), and `/` for the root.
- [`pstrhttp_get`](#pstrhttp_get) — Finds a value, searching the per-request values first, then from the matched route (or the root) up to the root.
- [`pstrhttp_ctx_set`](#pstrhttp_ctx_set) — Sets a per-request value, such as the user found by a guard.
- [`pstrhttp_defer`](#pstrhttp_defer) — Calls `fn(value)` when the exchange ends, whatever way it ends: the response was sent (or handed to the backend's library), the client left in the middle of the body, or shutdown cancelled it.
- [`pstrhttp_server`](#pstrhttp_server) — Returns the server that runs the exchange.
- [`pstrhttp_route_of`](#pstrhttp_route_of) — Returns the matched route, or NULL if none matched.
- [`pstrhttp_route_name`](#pstrhttp_route_name) — Returns the name of the matched route, or NULL.
- [`pstrhttp_arena`](#pstrhttp_arena) — Returns an arena allocator that is cleared after the exchange.
- [`pstrhttp_request_id`](#pstrhttp_request_id) — Returns a unique ID of the exchange.
- [`pstrhttp_log`](#pstrhttp_log) — Writes to the server log, prefixed with the request ID.
- [`pstrhttp_method`](#pstrhttp_method-2) — Returns the method as a `pstrhttp_method` bit.
- [`pstrhttp_method_name`](#pstrhttp_method_name) — Returns the method as sent by the client.
- [`pstrhttp_url`](#pstrhttp_url) — Returns the request target as sent by the client.
- [`pstrhttp_path`](#pstrhttp_path) — Returns the decoded and normalized path used for routing.
- [`pstrhttp_remote_addr`](#pstrhttp_remote_addr) — Returns the client address, as text (see `PSTRHTTP_OPT_TRUST_PROXY`).
- [`pstrhttp_is_secure`](#pstrhttp_is_secure) — Returns non-zero if the connection uses TLS, or with `PSTRHTTP_OPT_TRUST_PROXY`, if the proxy says the request did.
- [`pstrhttp_param`](#pstrhttp_param) — Returns a path parameter, or NULL.
- [`pstrhttp_param_int`](#pstrhttp_param_int) — Parses a path parameter as a decimal integer.
- [`pstrhttp_query`](#pstrhttp_query) — Returns the `index`-th value of a query parameter, or NULL.
- [`pstrhttp_header`](#pstrhttp_header) — Returns the `index`-th value of a header, or NULL.
- [`pstrhttp_header_each`](#pstrhttp_header_each) — Visits the request headers in the order received.
- [`pstrhttp_cookie`](#pstrhttp_cookie) — Returns a request cookie, or NULL.
- [`pstrhttp_body`](#pstrhttp_body) — Returns the buffered request body.
- [`pstrhttp_bearer`](#pstrhttp_bearer) — Returns the token of an `Authorization: Bearer` header, or NULL.
- [`pstrhttp_aborted`](#pstrhttp_aborted) — Returns non-zero if the client has disconnected, or shutdown gave up on the exchange (see `pstrhttp_stop`).
- [`pstrhttp_status`](#pstrhttp_status) — Sets the response status.
- [`pstrhttp_get_status`](#pstrhttp_get_status) — Returns the response status.
- [`pstrhttp_set_header`](#pstrhttp_set_header) — Sets a response header, replacing previous values.
- [`pstrhttp_add_header`](#pstrhttp_add_header) — Adds a response header, keeping previous values.
- [`pstrhttp_remove_header`](#pstrhttp_remove_header) — Removes a response header.
- [`pstrhttp_res_body`](#pstrhttp_res_body) — Returns the response body, empty by default.
- [`pstrhttp_send`](#pstrhttp_send) — Sets the status, `Content-Type` and body.
- [`pstrhttp_redirect`](#pstrhttp_redirect) — Responds with a redirect (301, 302, 303, 307 or 308).
- [`pstrhttp_send_file`](#pstrhttp_send_file) — Responds with a file, supporting ranges and conditional requests.
- [`pstrhttp_send_fd`](#pstrhttp_send_fd) — Responds with `length` bytes of `fd`, starting at `offset`, keeping the status and setting `Content-Type` if `type` isn't NULL.
- [`pstrhttp_send_fd_range`](#pstrhttp_send_fd_range) — Responds with the first `length` bytes of `fd`, supporting ranges: a GET with one byte range gets 206, or 416 if it can't be satisfied.
- [`pstrhttp_attachment`](#pstrhttp_attachment) — Sets `Content-Disposition`, so that browsers save the response as a file.
- [`pstrhttp_etag`](#pstrhttp_etag) — Sets `ETag`, and answers 304 if a GET or HEAD request has it in `If-None-Match` (weak comparison, and `*` matches).
- [`pstrhttp_cookie_flags`](#pstrhttp_cookie_flags) — Cookie attributes.
- [`pstrhttp_cookie`](#pstrhttp_cookie-2) — A cookie for `pstrhttp_set_cookie`.
- [`pstrhttp_set_cookie`](#pstrhttp_set_cookie) — Adds a `Set-Cookie` header.
- [`pstrhttp_throw`](#pstrhttp_throw) — Fails the exchange with an HTTP status and a message for the client, formatted into the arena.
- [`pstrhttp_error`](#pstrhttp_error) — In ERROR hooks: returns the status of the failure, 500 for errno results.
- [`pstrhttp_suspend`](#pstrhttp_suspend) — Suspends the exchange so it can be finished later, from any thread.
- [`pstrhttp_resume`](#pstrhttp_resume) — Resumes a suspended exchange with the result the suspended step would have returned, and the pipeline continues on a server thread.
- [`pstrhttp_stream`](#pstrhttp_stream) — Makes the response a stream, from a handler or hook (calling it again returns the same stream).
- [`pstrhttp_stream_write`](#pstrhttp_stream_write) — Queues a copy of `data` on a stream.
- [`pstrhttp_stream_event`](#pstrhttp_stream_event) — Queues one Server-Sent Event, like `pstrhttp_stream_write`.
- [`pstrhttp_stream_notify`](#pstrhttp_stream_notify) — Sets a callback, run on a server thread when the queue has room again after EAGAIN, or once when the stream is cut short (the client disconnected, shutdown, or an error response replaced it; then `pstrhttp_aborted` is true and writes fail with EPIPE).
- [`pstrhttp_stream_end`](#pstrhttp_stream_end) — Ends the stream: the response ends after the queued data.
- [`pstrhttp_ws_type`](#pstrhttp_ws_type) — Types of WebSocket messages.
- [`WebSocket endpoints`](#websocket-endpoints) — A WebSocket endpoint answers `GET` handshakes (RFC 6455, version 13, no body) like a route: BEFORE hooks run first, so guards, rate limits and `Origin` checks belong there (browsers don't apply CORS to WebSockets, so a cookie-authenticated endpoint must check `Origin` itself).
- [`pstrhttp_ws_vt`](#pstrhttp_ws_vt) — WebSocket callbacks, all optional.
- [`pstrhttp_ws`](#pstrhttp_ws) — Adds a WebSocket endpoint at `path`.
- [`pstrhttp_ws_send`](#pstrhttp_ws_send) — Queues a copy of a message.
- [`pstrhttp_ws_close`](#pstrhttp_ws_close) — Starts the closing handshake: queued messages go out first, later sends fail with EPIPE, and the peer has 5 seconds to answer.
- [`pstrhttp_ws_data`](#pstrhttp_ws_data) — Gets and sets a user pointer of the connection.
- [`pstrhttp_ws_get`](#pstrhttp_ws_get) — Finds a value from the endpoint node up to the root.
- [`pstrhttp_cors`](#pstrhttp_cors) — Options for `pstrhttp_use_cors`.
- [`pstrhttp_use_cors`](#pstrhttp_use_cors) — Handles CORS under `node`, in a BEFORE hook.
- [`pstrhttp_use_security_headers`](#pstrhttp_use_security_headers) — Adds common security headers under `node`, in an AFTER hook, to responses that don't have them yet (so handlers can override them): `X-Content-Type-Options: nosniff`, `Referrer-Policy: strict-origin-when-cross-origin`, `X-Frame-Options: SAMEORIGIN`, and on secure connections (`pstrhttp_is_secure`) `Strict-Transport-Security: max-age=31536000`.
- [`pstrhttp_use_rate_limit`](#pstrhttp_use_rate_limit) — Limits each client to `requests` per `windowMs` under `node`, in a BEFORE hook, answering 429 with `Retry-After` beyond that.
- [`pstrhttp_secure_equal`](#pstrhttp_secure_equal) — Compares two strings in time that depends only on their lengths, for tokens and password hashes.
- [`pstrhttp_compression`](#pstrhttp_compression) — Options for `pstrhttp_use_compression`.
- [`pstrhttp_use_compression`](#pstrhttp_use_compression) — Compresses responses under `node` with gzip, if the client accepts it.
- [`pstrhttp_header`](#pstrhttp_header-2) — A request header for `pstrhttp_dispatch`.
- [`pstrhttp_request`](#pstrhttp_request) — A request for `pstrhttp_dispatch`.
- [`pstrhttp_response`](#pstrhttp_response) — A response captured by `pstrhttp_dispatch`.
- [`pstrhttp_dispatch`](#pstrhttp_dispatch) — Runs a request through the whole pipeline without a network, waiting for deferred and streamed responses (forever, if a suspended exchange is never resumed).
- [`pstrhttp_response_header`](#pstrhttp_response_header) — Returns the first value of a header in a captured response, or NULL.
- [`pstrhttp_response_free`](#pstrhttp_response_free) — Frees a response captured by `pstrhttp_dispatch`.

<a id="pstrhttp_t"></a>

## `pstrhttp_t`

```c
typedef struct pstrhttp_t pstrhttp_t;
```

Server, see [`pstrhttp_open`](#pstrhttp_open).

<a id="pstrhttp_node_t"></a>

## `pstrhttp_node_t`

```c
typedef struct pstrhttp_node_t pstrhttp_node_t;
```

Node of the tree: the root, a group or a route.

<a id="pstrhttp_ctx_t"></a>

## `pstrhttp_ctx_t`

```c
typedef struct pstrhttp_ctx_t pstrhttp_ctx_t;
```

Context of one HTTP exchange.

<a id="pstrhttp_stream_t"></a>

## `pstrhttp_stream_t`

```c
typedef struct pstrhttp_stream_t pstrhttp_stream_t;
```

Streamed response, see [`pstrhttp_stream`](#pstrhttp_stream).

<a id="pstrhttp_ws_t"></a>

## `pstrhttp_ws_t`

```c
typedef struct pstrhttp_ws_t pstrhttp_ws_t;
```

WebSocket connection, see [`pstrhttp_ws`](#pstrhttp_ws).

## Constants

<a id="pstrhttp_method"></a>

### `pstrhttp_method`

```c
enum pstrhttp_method {
    PSTRHTTP_GET = 1u << 0,
    PSTRHTTP_HEAD = 1u << 1,
    PSTRHTTP_POST = 1u << 2,
    PSTRHTTP_PUT = 1u << 3,
    PSTRHTTP_DELETE = 1u << 4,
    PSTRHTTP_PATCH = 1u << 5,
    PSTRHTTP_OPTIONS = 1u << 6,
    PSTRHTTP_CONNECT = 1u << 7,
    PSTRHTTP_TRACE = 1u << 8,
    PSTRHTTP_OTHER = 1u << 15,
    PSTRHTTP_ANY = 0xFFFFu,
};
```

Request methods. Values are bits, so a route can accept several.

**Values**

- `PSTRHTTP_OTHER` — Any method not listed above, see [`pstrhttp_method_name`](#pstrhttp_method_name).

<a id="pstrhttp_result"></a>

### `pstrhttp_result`

```c
enum pstrhttp_result {
    PSTRHTTP_NEXT = 0,
    PSTRHTTP_END = 1,
    PSTRHTTP_PENDING = 2,
    PSTRHTTP_ERROR = 3,
};
```

Results returned by handlers and hooks.
A negative errno code (`-ENOMEM`) is also an error result, answered
with status 500 unless an ERROR hook handles it.

**Values**

- `PSTRHTTP_NEXT` — Continue with the next step of the pipeline.
- `PSTRHTTP_END` — Skip the remaining BEFORE hooks and the handler. AFTER hooks run.
  In an ERROR hook: the error is handled, skip the other ERROR hooks.
- `PSTRHTTP_PENDING` — The exchange was suspended with [`pstrhttp_suspend`](#pstrhttp_suspend).
- `PSTRHTTP_ERROR` — The exchange failed, see [`pstrhttp_throw`](#pstrhttp_throw).

<a id="pstrhttp_phase"></a>

### `pstrhttp_phase`

```c
enum pstrhttp_phase {
    PSTRHTTP_PHASE_BEFORE,
    PSTRHTTP_PHASE_AFTER,
    PSTRHTTP_PHASE_ERROR,
};
```

Points of the pipeline where hooks are attached.

**Values**

- `PSTRHTTP_PHASE_BEFORE` — Guards, authentication, validation
- `PSTRHTTP_PHASE_AFTER` — Response headers, transformation, access logs
- `PSTRHTTP_PHASE_ERROR` — Error responses (NestJS exception filters)

<a id="pstrhttp_backend"></a>

### `pstrhttp_backend`

```c
enum pstrhttp_backend {
    PSTRHTTP_BACKEND_AUTO = 0,
    PSTRHTTP_BACKEND_MICROHTTPD,
    PSTRHTTP_BACKEND_FASTCGI,
    PSTRHTTP_BACKEND_HTTP1,
};
```

HTTP backend implementations.

**Values**

- `PSTRHTTP_BACKEND_AUTO` — The built-in HTTP/1.1 server, or libmicrohttpd if TLS is enabled
  (see `struct pstrhttp_tls`) or the former wasn't built. Never
  FastCGI.
- `PSTRHTTP_BACKEND_MICROHTTPD` — libmicrohttpd, `pstring/http/microhttpd.h`
- `PSTRHTTP_BACKEND_FASTCGI` — FastCGI, `pstring/http/fastcgi.h`
- `PSTRHTTP_BACKEND_HTTP1` — Built-in HTTP/1.1 server, without TLS

<a id="pstrhttp_has_backend"></a>

### `pstrhttp_has_backend`

```c
int pstrhttp_has_backend(enum pstrhttp_backend backend);
```

Returns non-zero if `backend` was built into this library.

<a id="pstrhttp_opt_flags"></a>

### `pstrhttp_opt_flags`

```c
enum pstrhttp_opt_flags {
    PSTRHTTP_OPT_SOCKET = 1u << 0,
    PSTRHTTP_OPT_IPV6 = 1u << 1,
    PSTRHTTP_OPT_TRUST_PROXY = 1u << 2,
};
```

Flags for `struct pstrhttp_opt`.

**Values**

- `PSTRHTTP_OPT_SOCKET` — Use `socket` as the listening socket, instead of `address`/`port`.
- `PSTRHTTP_OPT_IPV6` — Listen on IPv6 (dual stack where supported).
- `PSTRHTTP_OPT_TRUST_PROXY` — Take the client address and scheme from the last element of the
  last `Forwarded` header, or without one from the last entries of
  `X-Forwarded-For` and `X-Forwarded-Proto`: the ones the nearest
  proxy added. Values that aren't IP addresses (or `http`/`https`)
  are ignored. Only enable behind a reverse proxy you control, which
  must add or replace these headers.

<a id="pstrhttp_log_level"></a>

### `pstrhttp_log_level`

```c
enum pstrhttp_log_level {
    PSTRHTTP_LOG_DEBUG,
    PSTRHTTP_LOG_INFO,
    PSTRHTTP_LOG_WARN,
    PSTRHTTP_LOG_ERROR,
};
```

Log levels for [`pstrhttp_log_fn`](#pstrhttp_log_fn).

## Callbacks

<a id="pstrhttp_fn"></a>

### `pstrhttp_fn`

```c
typedef int(pstrhttp_fn)(pstrhttp_ctx_t *ctx);
```

Route handler and hook.
Returns a [`pstrhttp_result`](#pstrhttp_result) or a negative errno code.

<a id="pstrhttp_init_fn"></a>

### `pstrhttp_init_fn`

```c
typedef int(pstrhttp_init_fn)(pstrhttp_node_t *node, void *user);
```

Initialization callback. Builds the tree under `node`.
Returns `0`, or an errno code to make [`pstrhttp_open`](#pstrhttp_open) fail.

<a id="pstrhttp_free_fn"></a>

### `pstrhttp_free_fn`

```c
typedef void(pstrhttp_free_fn)(void *value);
```

Destructor for values given to [`pstrhttp_set`](#pstrhttp_set) and [`pstrhttp_defer`](#pstrhttp_defer).

<a id="pstrhttp_log_fn"></a>

### `pstrhttp_log_fn`

```c
typedef void(pstrhttp_log_fn)(void *user, int level, const char *message);
```

Log sink. Called from any thread.

<a id="pstrhttp_data_fn"></a>

### `pstrhttp_data_fn`

```c
typedef int(pstrhttp_data_fn)(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
);
```

Receives a streamed request body in chunks.
Called with `length == 0` once the body is complete, before the handler.
Returns `0`, or an errno code to fail the exchange.
Body callbacks run on the thread reading the request, an I/O thread
even with `workers`, so they must not block.

<a id="pstrhttp_part"></a>

### `pstrhttp_part`

```c
struct pstrhttp_part {
    const pstring_t *name;
    const pstring_t *filename;
    const pstring_t *contentType;
};
```

One part of a `multipart/form-data` body.

**Members**

- `name` — Form field name
- `filename` — File name, or NULL for plain fields
- `contentType` — Content type, or NULL

<a id="pstrhttp_part_fn"></a>

### `pstrhttp_part_fn`

```c
typedef int(pstrhttp_part_fn)(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
);
```

Receives a `multipart/form-data` body in chunks.
For each part, called with its data in chunks of any size
(`length > 0`), then once with `length == 0`; `part` and its strings
stay valid until that call returns. After the last part, called with
`part == NULL`, before the handler. Returns `0`, or an errno code to
fail the exchange. Runs on an I/O thread, like [`pstrhttp_data_fn`](#pstrhttp_data_fn).

## Server

<a id="pstrhttp_limits"></a>

### `pstrhttp_limits`

```c
struct pstrhttp_limits {
    size_t maxBody;
    size_t maxHeaders;
    size_t maxConnections;
    size_t maxPerAddress;
    size_t maxWsMessage;
    unsigned headerTimeoutMs;
    unsigned bodyTimeoutMs;
    unsigned idleTimeoutMs;
};
```

Resource limits. Zero means the library default. Timeouts are the ones
of the built-in servers; they also refuse requests with more than
128 header fields (431).

**Members**

- `maxBody` — Bytes of a buffered request body (1 MiB)
- `maxHeaders` — Bytes of the request line and headers (16 KiB)
- `maxConnections` — Simultaneous connections
- `maxPerAddress` — Simultaneous connections from one address
- `maxWsMessage` — Bytes of one WebSocket message, either
  way (1 MiB)
- `headerTimeoutMs` — Time to receive the request headers (30 s)
- `bodyTimeoutMs` — Time between two body chunks (60 s)
- `idleTimeoutMs` — Keep-alive time between requests, and
  WebSocket silence: a ping after half,
  dropped after all of it (60 s)

<a id="pstrhttp_tls"></a>

### `pstrhttp_tls`

```c
struct pstrhttp_tls {
    const char *certFile;
    const char *keyFile;
    const char *keyPassword;
};
```

TLS settings. TLS is enabled when `certFile` is set. Only
libmicrohttpd has it, which `PSTRHTTP_BACKEND_AUTO` then selects; with
another backend, or without libmicrohttpd, [`pstrhttp_open`](#pstrhttp_open) fails with
ENOTSUP. The alternative is a reverse proxy, with
`PSTRHTTP_OPT_TRUST_PROXY`.

**Members**

- `certFile` — PEM certificate chain
- `keyFile` — PEM private key
- `keyPassword` — Private key password, or NULL

<a id="pstrhttp_opt"></a>

### `pstrhttp_opt`

```c
struct pstrhttp_opt {
    enum pstrhttp_backend backend;
    unsigned flags;

    const char *address;
    int port;
    int socket;

    unsigned ioThreads;
    unsigned workers;

    struct pstrhttp_limits limits;
    struct pstrhttp_tls tls;

    pstrhttp_init_fn *init;
    void *user;

    pstrhttp_log_fn *log;
    void *logUser;

    allocator_t *allocator;

    const void *backendOptions;
};
```

Server creation options. Zero-initialize, then set what you need.

**Members**

- `flags` — [`pstrhttp_opt_flags`](#pstrhttp_opt_flags)
- `address` — Address to bind, NULL for all interfaces
- `port` — Port to bind, 0 for an ephemeral port
- `socket` — Listening socket, used with `PSTRHTTP_OPT_SOCKET`. It stays the
  caller's: [`pstrhttp_close`](#pstrhttp_close) doesn't close it.
- `ioThreads` — Threads doing network I/O. 0 lets the backend decide.
- `workers` — Threads running hooks and handlers. 0 runs them on the I/O
  threads, which suits steps that never block. Otherwise each run of
  steps moves to a worker and back, and request bodies and
  responses stay on the I/O threads. Needs a backend that can
  suspend exchanges (ENOTSUP otherwise).
- `init` — Builds the tree. Required.
- `log` — Log sink, or NULL to discard. Initialization errors are reported
  here with a description of the failing builder call.
- `allocator` — Allocator for the server. Must be thread-safe. NULL for default.
- `backendOptions` — Backend-specific options, or NULL. Each backend header defines a
  struct whose first member is the `enum pstrhttp_backend` it is
  for. With `PSTRHTTP_BACKEND_AUTO` that member selects the backend,
  otherwise [`pstrhttp_open`](#pstrhttp_open) fails with EINVAL if they differ.

<a id="pstrhttp_open"></a>

### `pstrhttp_open`

```c
pstrhttp_t *pstrhttp_open(const struct pstrhttp_opt *options);
```

Creates a server, runs the initialization callback, compiles the
routes and binds the listening socket. No connections are accepted
until [`pstrhttp_run`](#pstrhttp_run) or [`pstrhttp_start`](#pstrhttp_start).
Returns NULL and sets errno on failure.

**Errors**

EINVAL, ENOMEM, EADDRINUSE, ENOTSUP, and errors from `init`.

<a id="pstrhttp_run"></a>

### `pstrhttp_run`

```c
int pstrhttp_run(pstrhttp_t *srv);
```

Serves requests on the calling thread until [`pstrhttp_stop`](#pstrhttp_stop).

<a id="pstrhttp_start"></a>

### `pstrhttp_start`

```c
int pstrhttp_start(pstrhttp_t *srv);
```

Serves requests on background threads and returns immediately.

<a id="pstrhttp_stop"></a>

### `pstrhttp_stop`

```c
void pstrhttp_stop(pstrhttp_t *srv, unsigned timeoutMs);
```

Stops accepting connections and lets exchanges in progress finish for
up to `timeoutMs`, then cancels the rest: suspended exchanges are
aborted ([`pstrhttp_aborted`](#pstrhttp_aborted)) and their connections closed without a
response. Steps that are running can't be interrupted; they are
aborted too and waited for. Streamed responses still going are closed
(see [`pstrhttp_stream_notify`](#pstrhttp_stream_notify)). Doesn't wait: [`pstrhttp_run`](#pstrhttp_run) returns, or
[`pstrhttp_close`](#pstrhttp_close) waits, until shutdown is complete. Calling it again
can shorten the timeout, never lengthen it.
Callable from any thread and from a signal handler.

<a id="pstrhttp_close"></a>

### `pstrhttp_close`

```c
void pstrhttp_close(pstrhttp_t *srv);
```

Stops the server if needed and waits for it, calls the destructors of
attached values and frees the server. Without an earlier
[`pstrhttp_stop`](#pstrhttp_stop) it stops with a timeout of 0. Cancelled exchanges
still get their [`pstrhttp_resume`](#pstrhttp_resume), and streams their
[`pstrhttp_stream_end`](#pstrhttp_stream_end), so this also waits for those: don't call them
from a thread that waits for `pstrhttp_close` to return.

<a id="pstrhttp_port"></a>

### `pstrhttp_port`

```c
int pstrhttp_port(const pstrhttp_t *srv);
```

Returns the bound port, useful with `port == 0`.

<a id="pstrhttp_root"></a>

### `pstrhttp_root`

```c
pstrhttp_node_t *pstrhttp_root(pstrhttp_t *srv);
```

Returns the root node. After initialization the tree can't be changed,
but values can still be read with [`pstrhttp_lookup`](#pstrhttp_lookup).

## Building the tree (initialization only)

<a id="pstrhttp_fail"></a>

### `pstrhttp_fail`

```c
int pstrhttp_fail(
    pstrhttp_node_t *node, int error, const char *format, ...
);
```

Makes [`pstrhttp_open`](#pstrhttp_open) fail with `error`, an errno code, and logs the
message. For initialization callbacks that can say more than the code
they return: `return pstrhttp_fail(node, EINVAL, "no color '%s'", s);`
Like after an error of a builder, later calls do nothing, and only the
first error is logged. Returns `error`, or EINVAL if it isn't positive.

<a id="path-syntax"></a>

### `Path syntax`

Paths of groups and routes follow these rules:

- Prefixes and paths are joined with `/`; leading, trailing and
  repeated slashes don't matter (`"/api/"` + `"users"` = `/api/users`).
- `/users/:id` captures one segment as parameter `id`.
- `/files/` `*path` captures the rest of the path, possibly empty, as
  parameter `path`. It is only allowed at the end of a route path.
- Patterns match decoded paths, so they can't contain `%`, `?`, `#`,
  control characters, or `.` and `..` segments.

Static segments win over parameters, and parameters over `*` captures;
if the rest of the path doesn't match, the next option is tried.
Two routes that can match the same path with the same method make
initialization fail, as does a parameter name used twice in one path.

Request paths are percent-decoded, repeated slashes and `.` segments
are removed, `..` segments are resolved and the trailing slash is
dropped before matching. Paths with `..` above the root, invalid
escapes, encoded NUL or encoded `/` are rejected with 400.

<a id="pstrhttp_group"></a>

### `pstrhttp_group`

```c
pstrhttp_node_t *pstrhttp_group(
    pstrhttp_node_t *parent, const char *prefix
);
```

Adds a group of routes under `prefix` (may be "" or NULL).

<a id="pstrhttp_mount"></a>

### `pstrhttp_mount`

```c
pstrhttp_node_t *pstrhttp_mount(
    pstrhttp_node_t *parent,
    const char *prefix,
    pstrhttp_init_fn *init,
    void *user
);
```

Adds a group under `prefix` and runs `init` on it.
This is the unit of reuse that other frameworks call a module.

<a id="pstrhttp_route"></a>

### `pstrhttp_route`

```c
pstrhttp_node_t *pstrhttp_route(
    pstrhttp_node_t *parent,
    unsigned methods,
    const char *path,
    pstrhttp_fn *handler
);
```

Adds a route that handles `methods` (a [`pstrhttp_method`](#pstrhttp_method) mask) at
`path`. A GET route also answers HEAD, unless a HEAD route exists.

<a id="pstrhttp_route_def"></a>

### `pstrhttp_route_def`

```c
struct pstrhttp_route_def {
    unsigned methods;
    const char *path;
    pstrhttp_fn *handler;
    const char *name;
};
```

Route definition for [`pstrhttp_routes`](#pstrhttp_routes).

**Members**

- `name` — Optional, see [`pstrhttp_name`](#pstrhttp_name)

<a id="pstrhttp_routes"></a>

### `pstrhttp_routes`

```c
int pstrhttp_routes(
    pstrhttp_node_t *parent, const struct pstrhttp_route_def *defs
);
```

Adds every route of a table that ends with a zeroed entry.

<a id="pstrhttp_name"></a>

### `pstrhttp_name`

```c
int pstrhttp_name(pstrhttp_node_t *node, const char *name);
```

Names a node, for logs, errors and [`pstrhttp_route_name`](#pstrhttp_route_name).

<a id="pstrhttp_use"></a>

### `pstrhttp_use`

```c
int pstrhttp_use(
    pstrhttp_node_t *node, enum pstrhttp_phase phase, pstrhttp_fn *hook
);
```

Attaches a hook to a node, applying to it and all its descendants.
Hooks of one node and phase run in the order they were added.

<a id="pstrhttp_body_limit"></a>

### `pstrhttp_body_limit`

```c
int pstrhttp_body_limit(pstrhttp_node_t *node, size_t limit);
```

Sets the largest buffered request body for `node` and its descendants.
0 rejects any request with a body (413).

<a id="pstrhttp_body_stream"></a>

### `pstrhttp_body_stream`

```c
int pstrhttp_body_stream(
    pstrhttp_node_t *route, pstrhttp_data_fn *fn, size_t limit
);
```

Makes a route stream its request body to `fn` instead of buffering it,
up to `limit` bytes in total.

<a id="pstrhttp_body_multipart"></a>

### `pstrhttp_body_multipart`

```c
int pstrhttp_body_multipart(
    pstrhttp_node_t *route, pstrhttp_part_fn *fn, size_t limit
);
```

Makes a route parse `multipart/form-data` bodies into `fn`, up to
`limit` bytes in total. Other content types are rejected (415), and
malformed bodies or boundaries with 400. Part headers are limited to
8 KiB; only `Content-Disposition` and `Content-Type` are kept.

<a id="pstrhttp_file_flags"></a>

### `pstrhttp_file_flags`

```c
enum pstrhttp_file_flags {
    PSTRHTTP_FILE_INDEX = 1u << 0,
    PSTRHTTP_FILE_DOTFILES = 1u << 1,
    PSTRHTTP_FILE_SYMLINKS = 1u << 2,
    PSTRHTTP_FILE_DOWNLOAD = 1u << 3,
    PSTRHTTP_FILE_IMMUTABLE = 1u << 4,
};
```

Flags for [`pstrhttp_static`](#pstrhttp_static) and [`pstrhttp_send_file`](#pstrhttp_send_file).

**Values**

- `PSTRHTTP_FILE_INDEX` — Serve `index.html` for directories
- `PSTRHTTP_FILE_DOTFILES` — Allow names starting with `.`
- `PSTRHTTP_FILE_SYMLINKS` — Follow symlinks leaving `dir`
- `PSTRHTTP_FILE_DOWNLOAD` — Add `Content-Disposition`
- `PSTRHTTP_FILE_IMMUTABLE` — Long-lived `Cache-Control`

<a id="pstrhttp_static"></a>

### `pstrhttp_static`

```c
pstrhttp_node_t *pstrhttp_static(
    pstrhttp_node_t *parent, const char *prefix, const char *dir, unsigned flags
);
```

Serves files from `dir` under `prefix` for GET and HEAD, like
[`pstrhttp_send_file`](#pstrhttp_send_file). Requests can't reach files outside of `dir`:
paths are normalized before routing, names starting with `.` are 404
unless `PSTRHTTP_FILE_DOTFILES`, `\` and `:` are refused, and unless
`PSTRHTTP_FILE_SYMLINKS` a symlink may only lead to a file inside
`dir`. A directory is 404, or with `PSTRHTTP_FILE_INDEX` serves its
`index.html`, after a 301 to the URL ending in `/`. A relative `dir`
is resolved against the working directory at each request. Missing
and unreadable files are both 404. The node's hooks run as for a
route, and with `workers` files are opened on a worker.

## Keyed values (configuration, decorators and dependencies)

<a id="pstrhttp_key_t"></a>

### `pstrhttp_key_t`

```c
typedef struct pstrhttp_key_t {
    const char *name;
} pstrhttp_key_t;
```

A key is identified by its address, so keys from different libraries
never collide and a misspelled key doesn't compile. The name is only
used in error messages.

<a id="pstrhttp_key"></a>

### `PSTRHTTP_KEY`

```c
#define PSTRHTTP_KEY(storage, ident, name)
```

Defines a key: `PSTRHTTP_KEY(static, DB_KEY, "db");`

<a id="pstrhttp_set"></a>

### `pstrhttp_set`

```c
int pstrhttp_set(
    pstrhttp_node_t *node,
    const pstrhttp_key_t *key,
    void *value,
    pstrhttp_free_fn *free
);
```

Attaches a value to a node and its descendants, replacing a value set
on the same node (whose `free` is called). `free` (may be NULL) is
called on it by [`pstrhttp_close`](#pstrhttp_close), or right away if this call fails, so
ownership always passes to the server. Values are shared by all
threads, so they must be thread-safe or read-only. Initialization only.

<a id="pstrhttp_require"></a>

### `pstrhttp_require`

```c
int pstrhttp_require(pstrhttp_node_t *node, const pstrhttp_key_t *key);
```

Declares that requests reaching `node` use `key`. Initialization fails
if a route under `node` can't resolve it, so [`pstrhttp_get`](#pstrhttp_get) never
returns NULL for it at runtime.

<a id="pstrhttp_lookup"></a>

### `pstrhttp_lookup`

```c
void *pstrhttp_lookup(
    const pstrhttp_node_t *node, const pstrhttp_key_t *key
);
```

Finds a value, searching from `node` up to the root. NULL if unset.

<a id="pstrhttp_node_path"></a>

### `pstrhttp_node_path`

```c
int pstrhttp_node_path(const pstrhttp_node_t *node, pstring_t *out);
```

Adds the full path pattern of `node` to the end of `out`: the prefixes of
the nodes above it and its own, joined with `/` (`/api/users/:id`), and
`/` for the root. Also during initialization, so a module can find out
where it was mounted and make links to its routes.

**Errors**

EINVAL, ENOMEM.

<a id="pstrhttp_get"></a>

### `pstrhttp_get`

```c
void *pstrhttp_get(pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key);
```

Finds a value, searching the per-request values first, then from the
matched route (or the root) up to the root. NULL if unset.

<a id="pstrhttp_ctx_set"></a>

### `pstrhttp_ctx_set`

```c
int pstrhttp_ctx_set(
    pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key, void *value
);
```

Sets a per-request value, such as the user found by a guard.

<a id="pstrhttp_defer"></a>

### `pstrhttp_defer`

```c
int pstrhttp_defer(
    pstrhttp_ctx_t *ctx, pstrhttp_free_fn *fn, void *value
);
```

Calls `fn(value)` when the exchange ends, whatever way it ends: the
response was sent (or handed to the backend's library), the client left
in the middle of the body, or shutdown cancelled it. Hooks don't run in
the last two cases, so this is the place to close files, remove
temporary ones and release locks.

Callable from hooks, handlers and body callbacks, any number of times;
the last value added is released first. Values in the arena and those of
[`pstrhttp_get`](#pstrhttp_get) are still valid then, and if `value` refers to `ctx`,
[`pstrhttp_aborted`](#pstrhttp_aborted) tells whether the exchange was cut short. A response
can't be changed anymore.

`fn` runs on the thread that ends the exchange: an I/O thread, which it
must not block, or the caller of [`pstrhttp_stream_end`](#pstrhttp_stream_end) or (after a
cancellation) [`pstrhttp_resume`](#pstrhttp_resume). A WebSocket handshake ends after the
`open` callback. If this call fails, `fn` is called right away, so
ownership always passes to the server.

**Errors**

EINVAL, ENOMEM.

## Context

<a id="pstrhttp_server"></a>

### `pstrhttp_server`

```c
pstrhttp_t *pstrhttp_server(pstrhttp_ctx_t *ctx);
```

Returns the server that runs the exchange.

<a id="pstrhttp_route_of"></a>

### `pstrhttp_route_of`

```c
const pstrhttp_node_t *pstrhttp_route_of(pstrhttp_ctx_t *ctx);
```

Returns the matched route, or NULL if none matched.

<a id="pstrhttp_route_name"></a>

### `pstrhttp_route_name`

```c
const char *pstrhttp_route_name(pstrhttp_ctx_t *ctx);
```

Returns the name of the matched route, or NULL.

<a id="pstrhttp_arena"></a>

### `pstrhttp_arena`

```c
allocator_t *pstrhttp_arena(pstrhttp_ctx_t *ctx);
```

Returns an arena allocator that is cleared after the exchange.

<a id="pstrhttp_request_id"></a>

### `pstrhttp_request_id`

```c
const pstring_t *pstrhttp_request_id(pstrhttp_ctx_t *ctx);
```

Returns a unique ID of the exchange. An `X-Request-Id` header of up
to 64 characters from `[A-Za-z0-9._:-]` is used when present, otherwise
16 hex digits are generated.

<a id="pstrhttp_log"></a>

### `pstrhttp_log`

```c
void pstrhttp_log(
    pstrhttp_ctx_t *ctx, int level, const char *format, ...
);
```

Writes to the server log, prefixed with the request ID.

## Request

<a id="pstrhttp_method-2"></a>

### `pstrhttp_method`

```c
unsigned pstrhttp_method(pstrhttp_ctx_t *ctx);
```

Returns the method as a [`pstrhttp_method`](#pstrhttp_method) bit.

<a id="pstrhttp_method_name"></a>

### `pstrhttp_method_name`

```c
const pstring_t *pstrhttp_method_name(pstrhttp_ctx_t *ctx);
```

Returns the method as sent by the client.

<a id="pstrhttp_url"></a>

### `pstrhttp_url`

```c
const pstring_t *pstrhttp_url(pstrhttp_ctx_t *ctx);
```

Returns the request target as sent by the client.

<a id="pstrhttp_path"></a>

### `pstrhttp_path`

```c
const pstring_t *pstrhttp_path(pstrhttp_ctx_t *ctx);
```

Returns the decoded and normalized path used for routing.

<a id="pstrhttp_remote_addr"></a>

### `pstrhttp_remote_addr`

```c
const pstring_t *pstrhttp_remote_addr(pstrhttp_ctx_t *ctx);
```

Returns the client address, as text (see `PSTRHTTP_OPT_TRUST_PROXY`).

<a id="pstrhttp_is_secure"></a>

### `pstrhttp_is_secure`

```c
int pstrhttp_is_secure(pstrhttp_ctx_t *ctx);
```

Returns non-zero if the connection uses TLS, or with
`PSTRHTTP_OPT_TRUST_PROXY`, if the proxy says the request did.

<a id="pstrhttp_param"></a>

### `pstrhttp_param`

```c
const pstring_t *pstrhttp_param(pstrhttp_ctx_t *ctx, const char *name);
```

Returns a path parameter, or NULL.

<a id="pstrhttp_param_int"></a>

### `pstrhttp_param_int`

```c
int pstrhttp_param_int(
    pstrhttp_ctx_t *ctx, const char *name, int64_t *out
);
```

Parses a path parameter as a decimal integer. `out` is only written
on success.

**Errors**

ENOENT (missing), EINVAL (not an integer), ERANGE.

<a id="pstrhttp_query"></a>

### `pstrhttp_query`

```c
const pstring_t *pstrhttp_query(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
);
```

Returns the `index`-th value of a query parameter, or NULL.
Parameters can repeat: `?tag=a&tag=b`.

<a id="pstrhttp_header"></a>

### `pstrhttp_header`

```c
const pstring_t *pstrhttp_header(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
);
```

Returns the `index`-th value of a header, or NULL.
Header names are case-insensitive.

<a id="pstrhttp_header_each"></a>

### `pstrhttp_header_each`

```c
int pstrhttp_header_each(
    pstrhttp_ctx_t *ctx,
    int (*fn)(const pstring_t *name, const pstring_t *value, void *user),
    void *user
);
```

Visits the request headers in the order received.
Stops and returns the callback's result when it is non-zero.

<a id="pstrhttp_cookie"></a>

### `pstrhttp_cookie`

```c
const pstring_t *pstrhttp_cookie(
    pstrhttp_ctx_t *ctx, const char *name
);
```

Returns a request cookie, or NULL.

<a id="pstrhttp_body"></a>

### `pstrhttp_body`

```c
const pstring_t *pstrhttp_body(pstrhttp_ctx_t *ctx);
```

Returns the buffered request body. Empty for streamed bodies.

<a id="pstrhttp_bearer"></a>

### `pstrhttp_bearer`

```c
const pstring_t *pstrhttp_bearer(pstrhttp_ctx_t *ctx);
```

Returns the token of an `Authorization: Bearer` header, or NULL.
The scheme is case-insensitive and the token must be a b64token
(RFC 6750); NULL as well if there are several `Authorization` headers.
Compare it with [`pstrhttp_secure_equal`](#pstrhttp_secure_equal).

<a id="pstrhttp_aborted"></a>

### `pstrhttp_aborted`

```c
int pstrhttp_aborted(pstrhttp_ctx_t *ctx);
```

Returns non-zero if the client has disconnected, or shutdown gave up
on the exchange (see [`pstrhttp_stop`](#pstrhttp_stop)). Long handlers and deferred work
should check it and stop early. A suspended exchange still needs its
[`pstrhttp_resume`](#pstrhttp_resume), but nothing more runs and nothing is sent.
A backend may only notice a disconnection once the exchange runs
again: libmicrohttpd doesn't watch suspended connections. The built-in
HTTP/1.1 server does, and takes a client that shut down its sending
side for one that left.

## Response

<a id="pstrhttp_status"></a>

### `pstrhttp_status`

```c
void pstrhttp_status(pstrhttp_ctx_t *ctx, int status);
```

Sets the response status. The default is 200.

<a id="pstrhttp_get_status"></a>

### `pstrhttp_get_status`

```c
int pstrhttp_get_status(pstrhttp_ctx_t *ctx);
```

Returns the response status.

<a id="pstrhttp_set_header"></a>

### `pstrhttp_set_header`

```c
int pstrhttp_set_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
);
```

Sets a response header, replacing previous values.
Names must be tokens; values with control characters other than tab
(CR, LF and NUL among them) are rejected (EINVAL). So are
`Content-Length` and `Transfer-Encoding`, which the server sets.

<a id="pstrhttp_add_header"></a>

### `pstrhttp_add_header`

```c
int pstrhttp_add_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
);
```

Adds a response header, keeping previous values.

<a id="pstrhttp_remove_header"></a>

### `pstrhttp_remove_header`

```c
int pstrhttp_remove_header(pstrhttp_ctx_t *ctx, const char *name);
```

Removes a response header.

<a id="pstrhttp_res_body"></a>

### `pstrhttp_res_body`

```c
pstring_t *pstrhttp_res_body(pstrhttp_ctx_t *ctx);
```

Returns the response body, empty by default.
Append to it with the pstring API. Not sent while a file body from
[`pstrhttp_send_fd`](#pstrhttp_send_fd) is set.

<a id="pstrhttp_send"></a>

### `pstrhttp_send`

```c
int pstrhttp_send(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *type,
    const char *data,
    size_t length
);
```

Sets the status, `Content-Type` and body. A NULL `type` means
`text/plain; charset=utf-8`. Returns `PSTRHTTP_END`, or a negative
errno code, so a handler can `return pstrhttp_send(...);`.

<a id="pstrhttp_redirect"></a>

### `pstrhttp_redirect`

```c
int pstrhttp_redirect(
    pstrhttp_ctx_t *ctx, int status, const char *location
);
```

Responds with a redirect (301, 302, 303, 307 or 308).
Returns `PSTRHTTP_END`, or a negative errno code.

<a id="pstrhttp_send_file"></a>

### `pstrhttp_send_file`

```c
int pstrhttp_send_file(
    pstrhttp_ctx_t *ctx, const char *path, unsigned flags
);
```

Responds with a file, supporting ranges and conditional requests.
`path` must not come from the request: use [`pstrhttp_static`](#pstrhttp_static) for that.
Sets `ETag` (strong, from size and modification time),
`Last-Modified`, `Accept-Ranges` and a `Content-Type` from the
extension, and answers 304 to a matching `If-None-Match` (else
`If-Modified-Since`) on GET and HEAD. A GET with one byte range gets
206, or 416 if it can't be satisfied; several ranges, or an `If-Range`
that doesn't match, get the whole file. Of the flags,
`PSTRHTTP_FILE_DOWNLOAD` and `PSTRHTTP_FILE_IMMUTABLE` apply.
Returns `PSTRHTTP_END`, or a negative errno code (`-ENOENT`, `-EISDIR`).

<a id="pstrhttp_send_fd"></a>

### `pstrhttp_send_fd`

```c
int pstrhttp_send_fd(
    pstrhttp_ctx_t *ctx,
    int fd,
    int64_t offset,
    int64_t length,
    const char *type
);
```

Responds with `length` bytes of `fd`, starting at `offset`, keeping
the status and setting `Content-Type` if `type` isn't NULL. The
descriptor is closed after the exchange, also on failure, or when a
later [`pstrhttp_send`](#pstrhttp_send) or an error replaces the body. It must be a
regular file: backends may send it with `sendfile`.
Returns `PSTRHTTP_END`, or a negative errno code.

<a id="pstrhttp_send_fd_range"></a>

### `pstrhttp_send_fd_range`

```c
int pstrhttp_send_fd_range(
    pstrhttp_ctx_t *ctx, int fd, int64_t length, const char *type
);
```

Responds with the first `length` bytes of `fd`, supporting ranges: a GET
with one byte range gets 206, or 416 if it can't be satisfied. The rest is
like [`pstrhttp_send_fd`](#pstrhttp_send_fd), except that the status becomes 200. For files
without a name, or with an `ETag` of their own: set it before, with
[`pstrhttp_etag`](#pstrhttp_etag). An `If-Range` only matches if that is strong and the same.
Returns `PSTRHTTP_END`, or a negative errno code.

<a id="pstrhttp_attachment"></a>

### `pstrhttp_attachment`

```c
int pstrhttp_attachment(pstrhttp_ctx_t *ctx, const char *name);
```

Sets `Content-Disposition`, so that browsers save the response as a file.
`name` is UTF-8 and can have any characters; only what follows the last
`/` is used.

**Errors**

EINVAL, ENOMEM.

<a id="pstrhttp_etag"></a>

### `pstrhttp_etag`

```c
int pstrhttp_etag(pstrhttp_ctx_t *ctx, const char *etag);
```

Sets `ETag`, and answers 304 if a GET or HEAD request has it in
`If-None-Match` (weak comparison, and `*` matches). `etag` is quoted:
`"v1"`, or `W/"v1"` if responses with it only mean the same. Returns
`PSTRHTTP_NEXT` if a full response is needed, `PSTRHTTP_END` after a 304,
or a negative errno code (`-EINVAL` for one that isn't valid). Files have
this built in.

Call it before the expensive part of a handler, but after anything that
leads to 404 or a redirect:

```c
int rc = pstrhttp_etag(ctx, etag);
if (rc != PSTRHTTP_NEXT)
    return rc;
```

The header stays if the exchange fails later: an ERROR hook can remove it.

<a id="pstrhttp_cookie_flags"></a>

### `pstrhttp_cookie_flags`

```c
enum pstrhttp_cookie_flags {
    PSTRHTTP_COOKIE_SECURE = 1u << 0,
    PSTRHTTP_COOKIE_HTTPONLY = 1u << 1,
    PSTRHTTP_COOKIE_LAX = 1u << 2,
    PSTRHTTP_COOKIE_STRICT = 1u << 3,
    PSTRHTTP_COOKIE_NONE = 1u << 4,
};
```

Cookie attributes.

**Values**

- `PSTRHTTP_COOKIE_LAX` — SameSite=Lax
- `PSTRHTTP_COOKIE_STRICT` — SameSite=Strict
- `PSTRHTTP_COOKIE_NONE` — SameSite=None, requires SECURE

<a id="pstrhttp_cookie-2"></a>

### `pstrhttp_cookie`

```c
struct pstrhttp_cookie {
    const char *name;
    const char *value;
    const char *path;
    const char *domain;
    int64_t maxAge;
    unsigned flags;
};
```

A cookie for [`pstrhttp_set_cookie`](#pstrhttp_set_cookie).

**Members**

- `path` — NULL for "/"
- `domain` — NULL for the request host only
- `maxAge` — Seconds, 0 for a session cookie, < 0 deletes
- `flags` — [`pstrhttp_cookie_flags`](#pstrhttp_cookie_flags)

<a id="pstrhttp_set_cookie"></a>

### `pstrhttp_set_cookie`

```c
int pstrhttp_set_cookie(
    pstrhttp_ctx_t *ctx, const struct pstrhttp_cookie *cookie
);
```

Adds a `Set-Cookie` header.

## Errors

<a id="pstrhttp_throw"></a>

### `pstrhttp_throw`

```c
int pstrhttp_throw(
    pstrhttp_ctx_t *ctx, int status, const char *format, ...
);
```

Fails the exchange with an HTTP status and a message for the client,
formatted into the arena. ERROR hooks decide how it is rendered; by
default it is sent as plain text.
Returns `PSTRHTTP_ERROR`: `return pstrhttp_throw(ctx, 404, "No user");`

<a id="pstrhttp_error"></a>

### `pstrhttp_error`

```c
int pstrhttp_error(
    pstrhttp_ctx_t *ctx, const pstring_t **message, int *errnum
);
```

In ERROR hooks: returns the status of the failure, 500 for errno
results. Writes the message (NULL for errno results) and the errno
code (0 for [`pstrhttp_throw`](#pstrhttp_throw)) to the outputs that aren't NULL.

## Deferred responses and streaming

<a id="pstrhttp_suspend"></a>

### `pstrhttp_suspend`

```c
int pstrhttp_suspend(pstrhttp_ctx_t *ctx);
```

Suspends the exchange so it can be finished later, from any thread.
The server thread moves on to other connections.
Returns `PSTRHTTP_PENDING`: `return pstrhttp_suspend(ctx);`

<a id="pstrhttp_resume"></a>

### `pstrhttp_resume`

```c
void pstrhttp_resume(pstrhttp_ctx_t *ctx, int result);
```

Resumes a suspended exchange with the result the suspended step would
have returned, and the pipeline continues on a server thread.
Callable from any thread, once per suspension, also after the
exchange was cancelled by shutdown (then it only releases `ctx`).
Never fails and never allocates, so it is safe on error paths.

<a id="pstrhttp_stream"></a>

### `pstrhttp_stream`

```c
pstrhttp_stream_t *pstrhttp_stream(pstrhttp_ctx_t *ctx);
```

Makes the response a stream, from a handler or hook (calling it
again returns the same stream). The status and headers are sent once
the pipeline is done, then the queued data as it comes, with chunked
encoding ([`pstrhttp_dispatch`](#pstrhttp_dispatch) collects it all). Another body set
afterwards ([`pstrhttp_send`](#pstrhttp_send), an error response) replaces the stream:
writes then fail with EPIPE, and `pstrhttp_stream` with EBUSY.

The context stays valid until both the response was sent and
[`pstrhttp_stream_end`](#pstrhttp_stream_end) was called; [`pstrhttp_close`](#pstrhttp_close) waits for that.
Returns NULL and sets errno on failure (EINVAL past the AFTER hooks).

<a id="pstrhttp_stream_write"></a>

### `pstrhttp_stream_write`

```c
int pstrhttp_stream_write(
    pstrhttp_stream_t *stream, const char *data, size_t length
);
```

Queues a copy of `data` on a stream. Callable from any thread, but
one at a time (writes, events and [`pstrhttp_stream_end`](#pstrhttp_stream_end) of a stream
must not overlap). The queue holds up to 64 writes and 1 MiB; a write
to an empty queue is always taken. Data written during the pipeline
is sent after it, so a handler that writes more gets EAGAIN.

**Errors**

EAGAIN (queue full: the notify callback runs once there is
room), EPIPE (the client disconnected, shutdown closed the stream or
an error response replaced it), EINVAL (after [`pstrhttp_stream_end`](#pstrhttp_stream_end)),
ENOMEM.

<a id="pstrhttp_stream_event"></a>

### `pstrhttp_stream_event`

```c
int pstrhttp_stream_event(
    pstrhttp_stream_t *stream,
    const char *event,
    const char *id,
    const char *data
);
```

Queues one Server-Sent Event, like [`pstrhttp_stream_write`](#pstrhttp_stream_write). `event`
and `id` may be NULL, and must not contain line breaks (EINVAL); line
breaks in `data` become several `data:` lines. Set the Content-Type
(`text/event-stream`) yourself.

<a id="pstrhttp_stream_notify"></a>

### `pstrhttp_stream_notify`

```c
void pstrhttp_stream_notify(
    pstrhttp_stream_t *stream,
    void (*fn)(pstrhttp_stream_t *, void *),
    void *user
);
```

Sets a callback, run on a server thread when the queue has room again
after EAGAIN, or once when the stream is cut short (the client
disconnected, shutdown, or an error response replaced it; then
[`pstrhttp_aborted`](#pstrhttp_aborted) is true and writes fail with EPIPE). It may write
and end the stream. With libmicrohttpd, a client leaving while
nothing is queued is only noticed at the next write. NULL removes it.

<a id="pstrhttp_stream_end"></a>

### `pstrhttp_stream_end`

```c
void pstrhttp_stream_end(pstrhttp_stream_t *stream);
```

Ends the stream: the response ends after the queued data. Required
for every stream, also after EPIPE. `stream` is invalid afterwards.

## WebSockets

<a id="pstrhttp_ws_type"></a>

### `pstrhttp_ws_type`

```c
enum pstrhttp_ws_type {
    PSTRHTTP_WS_TEXT = 1,
    PSTRHTTP_WS_BINARY = 2,
};
```

Types of WebSocket messages.

<a id="websocket-endpoints"></a>

### `WebSocket endpoints`

A WebSocket endpoint answers `GET` handshakes (RFC 6455, version 13,
no body) like a route: BEFORE hooks run first, so guards, rate limits
and `Origin` checks belong there (browsers don't apply CORS to
WebSockets, so a cookie-authenticated endpoint must check `Origin`
itself). Hooks may add headers to the 101, such as a chosen
`Sec-WebSocket-Protocol`; subprotocols and extensions are not
negotiated by the library (no compression). An AFTER hook may replace
the 101 with another response. Malformed handshakes get 400, a plain
request or another version 426, and backends without WebSockets 501
([`pstrhttp_dispatch`](#pstrhttp_dispatch) among them; [`pstrhttp_open`](#pstrhttp_open) refuses a tree with
WebSocket endpoints on such a backend with ENOTSUP).

Every connection of a server is served by one thread of its own: the
callbacks of all connections run there, one at a time, and must not
block. Pings are answered by the library, which also pings quiet
connections (see `limits.idleTimeoutMs`). Messages over
`limits.maxWsMessage` close the connection with 1009, invalid text
with 1007, protocol errors with 1002. [`pstrhttp_stop`](#pstrhttp_stop) sends 1001
(going away) to every client and drops those still open at the stop
timeout.

<a id="pstrhttp_ws_vt"></a>

### `pstrhttp_ws_vt`

```c
struct pstrhttp_ws_vt {
    int (*open)(pstrhttp_ws_t *ws, pstrhttp_ctx_t *ctx);

    int (*message)(
        pstrhttp_ws_t *ws,
        enum pstrhttp_ws_type type,
        const char *data,
        size_t length
    );

    void (*close)(pstrhttp_ws_t *ws, int code, const pstring_t *reason);
};
```

WebSocket callbacks, all optional.

**Members**

- `open` — Called after the upgrade. `ctx` is the upgrade request, whose
  values ([`pstrhttp_get`](#pstrhttp_get)) are still there, and is valid only during
  this call. Messages may be sent from here. Returns `0` to accept,
  or an errno code to close with 1008 (then `close` isn't called).
- `message` — Called for each complete message; text is valid UTF-8. `data` is
  valid during the call. Returns `0`, or an errno code to close
  with 1011.
- `close` — Called once when an accepted connection ends, also when the
  server closes. `code` and `reason` are the peer's close frame
  (1005 if it had no code), else ours if the peer left after it,
  else 1006 (gone without a close) or 1001 (server closing).
  `ws` is invalid after this returns.

<a id="pstrhttp_ws"></a>

### `pstrhttp_ws`

```c
pstrhttp_node_t *pstrhttp_ws(
    pstrhttp_node_t *parent, const char *path, const struct pstrhttp_ws_vt *vt
);
```

Adds a WebSocket endpoint at `path`. `vt` must outlive the server.

<a id="pstrhttp_ws_send"></a>

### `pstrhttp_ws_send`

```c
int pstrhttp_ws_send(
    pstrhttp_ws_t *ws,
    enum pstrhttp_ws_type type,
    const char *data,
    size_t length
);
```

Queues a copy of a message. Callable from any thread until the
`close` callback returns. A message to an empty queue always fits;
otherwise the queue holds 256 messages or 1 MiB.

**Errors**

EAGAIN (queue full: try again later), EPIPE (closing or
closed), EMSGSIZE (over `limits.maxWsMessage`), EINVAL (bad type, or
text that isn't valid UTF-8), ENOMEM.

<a id="pstrhttp_ws_close"></a>

### `pstrhttp_ws_close`

```c
void pstrhttp_ws_close(
    pstrhttp_ws_t *ws, int code, const char *reason
);
```

Starts the closing handshake: queued messages go out first, later
sends fail with EPIPE, and the peer has 5 seconds to answer. Codes
that can't be sent become 1000; the reason is cut to 123 bytes at a
character boundary, and dropped unless valid UTF-8. Only the first
call counts. Callable from any thread, like [`pstrhttp_ws_send`](#pstrhttp_ws_send).

<a id="pstrhttp_ws_data"></a>

### `pstrhttp_ws_data`

```c
void *pstrhttp_ws_data(pstrhttp_ws_t *ws);
void pstrhttp_ws_set_data(pstrhttp_ws_t *ws, void *data);
```

Gets and sets a user pointer of the connection.

<a id="pstrhttp_ws_get"></a>

### `pstrhttp_ws_get`

```c
void *pstrhttp_ws_get(pstrhttp_ws_t *ws, const pstrhttp_key_t *key);
```

Finds a value from the endpoint node up to the root.

## Security middleware

<a id="pstrhttp_cors"></a>

### `pstrhttp_cors`

```c
struct pstrhttp_cors {
    const char *const *origins;
    unsigned methods;
    const char *headers;
    const char *exposeHeaders;
    unsigned maxAge;
    int credentials;
};
```

Options for [`pstrhttp_use_cors`](#pstrhttp_use_cors).

**Members**

- `origins` — NULL-terminated list of origins (`https://app.example`), compared
  whole and ignoring case; "*" for any.
- `methods` — Allowed methods, 0 for those of the routes
- `headers` — Allowed request headers (`"Content-Type, Authorization"`), or NULL
  for only the CORS-safelisted ones.
- `exposeHeaders` — Exposed response headers, or NULL
- `maxAge` — Seconds to cache preflight results, or 0
- `credentials` — Allow credentials, not with "*"

<a id="pstrhttp_use_cors"></a>

### `pstrhttp_use_cors`

```c
int pstrhttp_use_cors(
    pstrhttp_node_t *node, const struct pstrhttp_cors *options
);
```

Handles CORS under `node`, in a BEFORE hook. The options are copied.
The nearest node's settings apply, once per request.

Requests with an allowed `Origin` get `Access-Control-Allow-Origin`
(and `Access-Control-Allow-Credentials`, `-Expose-Headers`), also
when they fail; others get no CORS headers and are processed anyway,
the browser enforces the result. `Vary: Origin` is added unless the
origin is "*".

Preflights (OPTIONS with `Origin` and `Access-Control-Request-Method`)
get 204, with the allowed methods, headers and max age if the origin
is allowed. A path without an OPTIONS route has its preflights
answered by the root pipeline with the settings of the route they ask
about: only root hooks run, so guards on groups don't see them. On a
route that takes OPTIONS the hook answers instead, ending the BEFORE
hooks: add CORS before guards there.

**Errors**

EINVAL (no origins, "*" with credentials, invalid values).

<a id="pstrhttp_use_security_headers"></a>

### `pstrhttp_use_security_headers`

```c
int pstrhttp_use_security_headers(
    pstrhttp_node_t *node, const char *csp
);
```

Adds common security headers under `node`, in an AFTER hook, to
responses that don't have them yet (so handlers can override them):
`X-Content-Type-Options: nosniff`,
`Referrer-Policy: strict-origin-when-cross-origin`,
`X-Frame-Options: SAMEORIGIN`, and on secure connections
([`pstrhttp_is_secure`](#pstrhttp_is_secure)) `Strict-Transport-Security: max-age=31536000`.
`csp` sets `Content-Security-Policy` (may be NULL); a value that isn't
a valid header value is EINVAL.

<a id="pstrhttp_use_rate_limit"></a>

### `pstrhttp_use_rate_limit`

```c
int pstrhttp_use_rate_limit(
    pstrhttp_node_t *node, unsigned requests, unsigned windowMs
);
```

Limits each client to `requests` per `windowMs` under `node`, in a BEFORE hook, answering 429 with
`Retry-After` beyond that. A client may send `requests` at once, then
one every `windowMs / requests`. A client is an IPv4 address or an IPv6
/64 (of [`pstrhttp_remote_addr`](#pstrhttp_remote_addr)), as a single computer can use every
address in the latter. Nested limits all apply, each with
its own count. Each limit tracks up to 65536 clients; when that
fills up, the ones closest to their full allowance are forgotten
first. Both arguments must be non-zero (EINVAL).

<a id="pstrhttp_secure_equal"></a>

### `pstrhttp_secure_equal`

```c
int pstrhttp_secure_equal(const pstring_t *a, const pstring_t *b);
```

Compares two strings in time that depends only on their lengths, for
tokens and password hashes. Returns non-zero if they are equal; NULL
is equal to nothing.

## Compression

<a id="pstrhttp_compression"></a>

### `pstrhttp_compression`

```c
struct pstrhttp_compression {
    int level;
    size_t minLength;
    size_t maxLength;
};
```

Options for [`pstrhttp_use_compression`](#pstrhttp_use_compression). Zero for a default.

**Members**

- `level` — 1 (fast) to 9 (small), 0 for 6, -1 for none
- `minLength` — Smaller bodies are sent as they are, 0 for 1 KiB
- `maxLength` — Larger ones as well, 0 for 1 MiB

<a id="pstrhttp_use_compression"></a>

### `pstrhttp_use_compression`

```c
int pstrhttp_use_compression(
    pstrhttp_node_t *node, const struct pstrhttp_compression *options
);
```

Compresses responses under `node` with gzip, if the client accepts it. The
options are copied, NULL means the defaults, and the nearest node's apply.

This is done once, after all hooks: AFTER hooks see and change the plain
body, wherever they are. Bodies from memory and files are compressed if
their `Content-Type` is text, JSON, XML, JavaScript or another format that
isn't compressed already, and if that makes them smaller. Those responses
get `Vary: Accept-Encoding`, for every client.

A compressed response has a weak `ETag`, as its bytes differ, and no
`Accept-Ranges`. Conditional requests still match. Streams, ranges and
responses with `Content-Encoding` or `Cache-Control: no-transform` are left
alone; use the latter for a page that has both a secret and text chosen by
others, whose size could tell them the secret (the BREACH attack).

Nothing is cached, so each response takes time: about 25 ms for 1 MiB at
the default level. With `workers` that happens on a worker.

**Errors**

EINVAL (invalid level), ENOMEM, ENOTSUP (the library was built
without the `compression` option).

## Testing

<a id="pstrhttp_header-2"></a>

### `pstrhttp_header`

```c
struct pstrhttp_header {
    const char *name;
    const char *value;
};
```

A request header for [`pstrhttp_dispatch`](#pstrhttp_dispatch).

<a id="pstrhttp_request"></a>

### `pstrhttp_request`

```c
struct pstrhttp_request {
    const char *method;
    const char *url;
    const struct pstrhttp_header *headers;
    size_t headerCount;
    const char *body;
    size_t bodyLength;
    const char *remoteAddr;
};
```

A request for [`pstrhttp_dispatch`](#pstrhttp_dispatch).

**Members**

- `method` — "GET" when NULL
- `remoteAddr` — "127.0.0.1" when NULL

<a id="pstrhttp_response"></a>

### `pstrhttp_response`

```c
struct pstrhttp_response {
    int status;
    pstring_t headers;
    pstring_t body;
};
```

A response captured by [`pstrhttp_dispatch`](#pstrhttp_dispatch).

**Members**

- `headers` — Raw header block, `Name: value\r\n` lines

<a id="pstrhttp_dispatch"></a>

### `pstrhttp_dispatch`

```c
int pstrhttp_dispatch(
    pstrhttp_t *srv,
    const struct pstrhttp_request *req,
    struct pstrhttp_response *out
);
```

Runs a request through the whole pipeline without a network, waiting
for deferred and streamed responses (forever, if a suspended exchange
is never resumed). The server must be open, but doesn't need to be
running. `Content-Length` is added when there is a body and neither it
nor `Transfer-Encoding` is given. `out->headers` holds the response
headers and `Content-Length`; HEAD responses have no body. Free `out`
with [`pstrhttp_response_free`](#pstrhttp_response_free).

<a id="pstrhttp_response_header"></a>

### `pstrhttp_response_header`

```c
const char *pstrhttp_response_header(
    const struct pstrhttp_response *res, const char *name, size_t *length
);
```

Returns the first value of a header in a captured response, or NULL.

<a id="pstrhttp_response_free"></a>

### `pstrhttp_response_free`

```c
void pstrhttp_response_free(struct pstrhttp_response *res);
```

Frees a response captured by [`pstrhttp_dispatch`](#pstrhttp_dispatch).

