/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/** Module: HTTP server framework.

    A server is a tree of nodes. The root node is created with the server,
    groups add a path prefix, and routes are the leaves that handle requests.
    Hooks and keyed values can be attached to any node and apply to all of
    its descendants.

    The tree is built once, inside the initialization callback passed to
    `pstrhttp_open`, and is read-only afterwards. Routing tables and value
    lookups are compiled when the callback returns, so requests never take
    a lock to read them.

    Builder functions use sticky errors: the first failure is recorded in
    the server, later builder calls do nothing, and `pstrhttp_open` fails
    with that error. Their return values don't need to be checked.

    Every request is processed through a context (`pstrhttp_ctx_t`), which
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
    (`pstrhttp_route_of` returns NULL), so CORS preflights, logging and
    custom 404 pages work. Unmatched requests fail with 404, or 405 with
    an `Allow` header, and invalid ones with 400, after the root's BEFORE
    hooks.

    Unless stated otherwise, functions return `0` on success or a positive
    errno code on failure, and strings returned by accessors are slices
    valid until the end of the exchange.
*/

#ifndef PSTRING_HTTP_H
#define PSTRING_HTTP_H

#include <pstring/core.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PSTR_INLINE
    #define PSTR_INLINE static inline
#endif

#ifndef PSTR_API
    #define PSTR_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct allocator_t allocator_t;

/** Server, see `pstrhttp_open`. */
typedef struct pstrhttp_t pstrhttp_t;

/** Node of the tree: the root, a group or a route. */
typedef struct pstrhttp_node_t pstrhttp_node_t;

/** Context of one HTTP exchange. */
typedef struct pstrhttp_ctx_t pstrhttp_ctx_t;

/** Streamed response, see `pstrhttp_stream`. */
typedef struct pstrhttp_stream_t pstrhttp_stream_t;

/** WebSocket connection, see `pstrhttp_ws`. */
typedef struct pstrhttp_ws_t pstrhttp_ws_t;

/** Group: Constants */

/** Request methods. Values are bits, so a route can accept several. */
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
    /** Any method not listed above, see `pstrhttp_method_name`. */
    PSTRHTTP_OTHER = 1u << 15,
    PSTRHTTP_ANY = 0xFFFFu,
};

/** Results returned by handlers and hooks.
    A negative errno code (`-ENOMEM`) is also an error result, answered
    with status 500 unless an ERROR hook handles it.
*/
enum pstrhttp_result {
    /** Continue with the next step of the pipeline. */
    PSTRHTTP_NEXT = 0,
    /** Skip the remaining BEFORE hooks and the handler. AFTER hooks run.
        In an ERROR hook: the error is handled, skip the other ERROR hooks.
    */
    PSTRHTTP_END = 1,
    /** The exchange was suspended with `pstrhttp_suspend`. */
    PSTRHTTP_PENDING = 2,
    /** The exchange failed, see `pstrhttp_throw`. */
    PSTRHTTP_ERROR = 3,
};

/** Points of the pipeline where hooks are attached. */
enum pstrhttp_phase {
    PSTRHTTP_PHASE_BEFORE, /**< Guards, authentication, validation */
    PSTRHTTP_PHASE_AFTER,  /**< Response headers, transformation, access logs */
    PSTRHTTP_PHASE_ERROR,  /**< Error responses (NestJS exception filters) */
};

/** HTTP backend implementations. */
enum pstrhttp_backend {
    /** The built-in HTTP/1.1 server, or libmicrohttpd if TLS is enabled
        (see `struct pstrhttp_tls`) or the former wasn't built. Never
        FastCGI. */
    PSTRHTTP_BACKEND_AUTO = 0,
    /** libmicrohttpd, `pstring/http/microhttpd.h` */
    PSTRHTTP_BACKEND_MICROHTTPD,
    PSTRHTTP_BACKEND_FASTCGI, /**< FastCGI, `pstring/http/fastcgi.h` */
    PSTRHTTP_BACKEND_HTTP1,   /**< Built-in HTTP/1.1 server, without TLS */
};

/** Returns non-zero if `backend` was built into this library. */
PSTR_API int pstrhttp_has_backend(enum pstrhttp_backend backend);

/** Flags for `struct pstrhttp_opt`. */
enum pstrhttp_opt_flags {
    /** Use `socket` as the listening socket, instead of `address`/`port`. */
    PSTRHTTP_OPT_SOCKET = 1u << 0,
    /** Listen on IPv6 (dual stack where supported). */
    PSTRHTTP_OPT_IPV6 = 1u << 1,
    /** Take the client address and scheme from the last element of the
        last `Forwarded` header, or without one from the last entries of
        `X-Forwarded-For` and `X-Forwarded-Proto`: the ones the nearest
        proxy added. Values that aren't IP addresses (or `http`/`https`)
        are ignored. Only enable behind a reverse proxy you control, which
        must add or replace these headers. */
    PSTRHTTP_OPT_TRUST_PROXY = 1u << 2,
};

/** Log levels for `pstrhttp_log_fn`. */
enum pstrhttp_log_level {
    PSTRHTTP_LOG_DEBUG,
    PSTRHTTP_LOG_INFO,
    PSTRHTTP_LOG_WARN,
    PSTRHTTP_LOG_ERROR,
};

/** Group: Callbacks */

/** Route handler and hook.
    Returns a `pstrhttp_result` or a negative errno code.
*/
typedef int(pstrhttp_fn)(pstrhttp_ctx_t *ctx);

/** Initialization callback. Builds the tree under `node`.
    Returns `0`, or an errno code to make `pstrhttp_open` fail.
*/
typedef int(pstrhttp_init_fn)(pstrhttp_node_t *node, void *user);

/** Destructor for values given to `pstrhttp_set` and `pstrhttp_defer`. */
typedef void(pstrhttp_free_fn)(void *value);

/** Log sink. Called from any thread. */
typedef void(pstrhttp_log_fn)(void *user, int level, const char *message);

/** Receives a streamed request body in chunks.
    Called with `length == 0` once the body is complete, before the handler.
    Returns `0`, or an errno code to fail the exchange.
    Body callbacks run on the thread reading the request, an I/O thread
    even with `workers`, so they must not block.
*/
typedef int(pstrhttp_data_fn)(
    pstrhttp_ctx_t *ctx, const char *data, size_t length
);

/** One part of a `multipart/form-data` body. */
struct pstrhttp_part {
    const pstring_t *name;        /**< Form field name */
    const pstring_t *filename;    /**< File name, or NULL for plain fields */
    const pstring_t *contentType; /**< Content type, or NULL */
};

/** Receives a `multipart/form-data` body in chunks.
    For each part, called with its data in chunks of any size
    (`length > 0`), then once with `length == 0`; `part` and its strings
    stay valid until that call returns. After the last part, called with
    `part == NULL`, before the handler. Returns `0`, or an errno code to
    fail the exchange. Runs on an I/O thread, like `pstrhttp_data_fn`.
*/
typedef int(pstrhttp_part_fn)(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
);

/** Group: Server */

/** Resource limits. Zero means the library default. Timeouts are the ones
    of the built-in servers; they also refuse requests with more than
    128 header fields (431). */
struct pstrhttp_limits {
    size_t maxBody;    /**< Bytes of a buffered request body (1 MiB) */
    size_t maxHeaders; /**< Bytes of the request line and headers (16 KiB) */
    size_t maxConnections;    /**< Simultaneous connections */
    size_t maxPerAddress;     /**< Simultaneous connections from one address */
    size_t maxWsMessage;      /**< Bytes of one WebSocket message, either
                               way (1 MiB) */
    unsigned headerTimeoutMs; /**< Time to receive the request headers (30 s) */
    unsigned bodyTimeoutMs;   /**< Time between two body chunks (60 s) */
    unsigned idleTimeoutMs;   /**< Keep-alive time between requests, and
                                  WebSocket silence: a ping after half,
                                  dropped after all of it (60 s) */
};

/** TLS settings. TLS is enabled when `certFile` is set. Only
    libmicrohttpd has it, which `PSTRHTTP_BACKEND_AUTO` then selects; with
    another backend, or without libmicrohttpd, `pstrhttp_open` fails with
    ENOTSUP. The alternative is a reverse proxy, with
    `PSTRHTTP_OPT_TRUST_PROXY`. */
struct pstrhttp_tls {
    const char *certFile;    /**< PEM certificate chain */
    const char *keyFile;     /**< PEM private key */
    const char *keyPassword; /**< Private key password, or NULL */
};

/** Server creation options. Zero-initialize, then set what you need. */
struct pstrhttp_opt {
    enum pstrhttp_backend backend;
    unsigned flags; /**< `pstrhttp_opt_flags` */

    const char *address; /**< Address to bind, NULL for all interfaces */
    int port;            /**< Port to bind, 0 for an ephemeral port */
    /** Listening socket, used with `PSTRHTTP_OPT_SOCKET`. It stays the
        caller's: `pstrhttp_close` doesn't close it. */
    int socket;

    /** Threads doing network I/O. 0 lets the backend decide. */
    unsigned ioThreads;
    /** Threads running hooks and handlers. 0 runs them on the I/O
        threads, which suits steps that never block. Otherwise each run of
        steps moves to a worker and back, and request bodies and
        responses stay on the I/O threads. Needs a backend that can
        suspend exchanges (ENOTSUP otherwise). */
    unsigned workers;

    struct pstrhttp_limits limits;
    struct pstrhttp_tls tls;

    /** Builds the tree. Required. */
    pstrhttp_init_fn *init;
    void *user;

    /** Log sink, or NULL to discard. Initialization errors are reported
        here with a description of the failing builder call. */
    pstrhttp_log_fn *log;
    void *logUser;

    /** Allocator for the server. Must be thread-safe. NULL for default. */
    allocator_t *allocator;

    /** Backend-specific options, or NULL. Each backend header defines a
        struct whose first member is the `enum pstrhttp_backend` it is
        for. With `PSTRHTTP_BACKEND_AUTO` that member selects the backend,
        otherwise `pstrhttp_open` fails with EINVAL if they differ. */
    const void *backendOptions;
};

/** Creates a server, runs the initialization callback, compiles the
    routes and binds the listening socket. No connections are accepted
    until `pstrhttp_run` or `pstrhttp_start`.
    Returns NULL and sets errno on failure.
    Errors: EINVAL, ENOMEM, EADDRINUSE, ENOTSUP, and errors from `init`.
*/
PSTR_API pstrhttp_t *pstrhttp_open(const struct pstrhttp_opt *options);

/** Serves requests on the calling thread until `pstrhttp_stop`. */
PSTR_API int pstrhttp_run(pstrhttp_t *srv);

/** Serves requests on background threads and returns immediately. */
PSTR_API int pstrhttp_start(pstrhttp_t *srv);

/** Stops accepting connections and lets exchanges in progress finish for
    up to `timeoutMs`, then cancels the rest: suspended exchanges are
    aborted (`pstrhttp_aborted`) and their connections closed without a
    response. Steps that are running can't be interrupted; they are
    aborted too and waited for. Streamed responses still going are closed
    (see `pstrhttp_stream_notify`). Doesn't wait: `pstrhttp_run` returns, or
    `pstrhttp_close` waits, until shutdown is complete. Calling it again
    can shorten the timeout, never lengthen it.
    Callable from any thread and from a signal handler.
*/
PSTR_API void pstrhttp_stop(pstrhttp_t *srv, unsigned timeoutMs);

/** Stops the server if needed and waits for it, calls the destructors of
    attached values and frees the server. Without an earlier
    `pstrhttp_stop` it stops with a timeout of 0. Cancelled exchanges
    still get their `pstrhttp_resume`, and streams their
    `pstrhttp_stream_end`, so this also waits for those: don't call them
    from a thread that waits for `pstrhttp_close` to return.
*/
PSTR_API void pstrhttp_close(pstrhttp_t *srv);

/** Returns the bound port, useful with `port == 0`. */
PSTR_API int pstrhttp_port(const pstrhttp_t *srv);

/** Returns the root node. After initialization the tree can't be changed,
    but values can still be read with `pstrhttp_lookup`.
*/
PSTR_API pstrhttp_node_t *pstrhttp_root(pstrhttp_t *srv);

/** Group: Building the tree (initialization only) */

/** Makes `pstrhttp_open` fail with `error`, an errno code, and logs the
    message. For initialization callbacks that can say more than the code
    they return: `return pstrhttp_fail(node, EINVAL, "no color '%s'", s);`
    Like after an error of a builder, later calls do nothing, and only the
    first error is logged. Returns `error`, or EINVAL if it isn't positive.
*/
PSTR_API int pstrhttp_fail(
    pstrhttp_node_t *node, int error, const char *format, ...
);

/** Name: Path syntax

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
*/

/** Adds a group of routes under `prefix` (may be "" or NULL). */
PSTR_API pstrhttp_node_t *pstrhttp_group(
    pstrhttp_node_t *parent, const char *prefix
);

/** Adds a group under `prefix` and runs `init` on it.
    This is the unit of reuse that other frameworks call a module.
*/
PSTR_API pstrhttp_node_t *pstrhttp_mount(
    pstrhttp_node_t *parent,
    const char *prefix,
    pstrhttp_init_fn *init,
    void *user
);

/** Adds a route that handles `methods` (a `pstrhttp_method` mask) at
    `path`. A GET route also answers HEAD, unless a HEAD route exists.
*/
PSTR_API pstrhttp_node_t *pstrhttp_route(
    pstrhttp_node_t *parent,
    unsigned methods,
    const char *path,
    pstrhttp_fn *handler
);

/** Route definition for `pstrhttp_routes`. */
struct pstrhttp_route_def {
    unsigned methods;
    const char *path;
    pstrhttp_fn *handler;
    const char *name; /**< Optional, see `pstrhttp_name` */
};

/** Adds every route of a table that ends with a zeroed entry. */
PSTR_API int pstrhttp_routes(
    pstrhttp_node_t *parent, const struct pstrhttp_route_def *defs
);

/** Names a node, for logs, errors and `pstrhttp_route_name`. */
PSTR_API int pstrhttp_name(pstrhttp_node_t *node, const char *name);

/** Attaches a hook to a node, applying to it and all its descendants.
    Hooks of one node and phase run in the order they were added.
*/
PSTR_API int pstrhttp_use(
    pstrhttp_node_t *node, enum pstrhttp_phase phase, pstrhttp_fn *hook
);

/** Sets the largest buffered request body for `node` and its descendants.
    0 rejects any request with a body (413).
*/
PSTR_API int pstrhttp_body_limit(pstrhttp_node_t *node, size_t limit);

/** Makes a route stream its request body to `fn` instead of buffering it,
    up to `limit` bytes in total.
*/
PSTR_API int pstrhttp_body_stream(
    pstrhttp_node_t *route, pstrhttp_data_fn *fn, size_t limit
);

/** Makes a route parse `multipart/form-data` bodies into `fn`, up to
    `limit` bytes in total. Other content types are rejected (415), and
    malformed bodies or boundaries with 400. Part headers are limited to
    8 KiB; only `Content-Disposition` and `Content-Type` are kept.
*/
PSTR_API int pstrhttp_body_multipart(
    pstrhttp_node_t *route, pstrhttp_part_fn *fn, size_t limit
);

/** Flags for `pstrhttp_static` and `pstrhttp_send_file`. */
enum pstrhttp_file_flags {
    PSTRHTTP_FILE_INDEX = 1u << 0,    /**< Serve `index.html` for directories */
    PSTRHTTP_FILE_DOTFILES = 1u << 1, /**< Allow names starting with `.` */
    PSTRHTTP_FILE_SYMLINKS = 1u << 2, /**< Follow symlinks leaving `dir` */
    PSTRHTTP_FILE_DOWNLOAD = 1u << 3, /**< Add `Content-Disposition` */
    PSTRHTTP_FILE_IMMUTABLE = 1u << 4, /**< Long-lived `Cache-Control` */
};

/** Serves files from `dir` under `prefix` for GET and HEAD, like
    `pstrhttp_send_file`. Requests can't reach files outside of `dir`:
    paths are normalized before routing, names starting with `.` are 404
    unless `PSTRHTTP_FILE_DOTFILES`, `\` and `:` are refused, and unless
    `PSTRHTTP_FILE_SYMLINKS` a symlink may only lead to a file inside
    `dir`. A directory is 404, or with `PSTRHTTP_FILE_INDEX` serves its
    `index.html`, after a 301 to the URL ending in `/`. A relative `dir`
    is resolved against the working directory at each request. Missing
    and unreadable files are both 404. The node's hooks run as for a
    route, and with `workers` files are opened on a worker.
*/
PSTR_API pstrhttp_node_t *pstrhttp_static(
    pstrhttp_node_t *parent, const char *prefix, const char *dir, unsigned flags
);

/** Group: Keyed values (configuration, decorators and dependencies) */

/** A key is identified by its address, so keys from different libraries
    never collide and a misspelled key doesn't compile. The name is only
    used in error messages.
*/
typedef struct pstrhttp_key_t {
    const char *name;
} pstrhttp_key_t;

/** Defines a key: `PSTRHTTP_KEY(static, DB_KEY, "db");` */
#define PSTRHTTP_KEY(storage, ident, name)        \
    storage const pstrhttp_key_t ident = { name }

/** Attaches a value to a node and its descendants, replacing a value set
    on the same node (whose `free` is called). `free` (may be NULL) is
    called on it by `pstrhttp_close`, or right away if this call fails, so
    ownership always passes to the server. Values are shared by all
    threads, so they must be thread-safe or read-only. Initialization only.
*/
PSTR_API int pstrhttp_set(
    pstrhttp_node_t *node,
    const pstrhttp_key_t *key,
    void *value,
    pstrhttp_free_fn *free
);

/** Declares that requests reaching `node` use `key`. Initialization fails
    if a route under `node` can't resolve it, so `pstrhttp_get` never
    returns NULL for it at runtime.
*/
PSTR_API int pstrhttp_require(pstrhttp_node_t *node, const pstrhttp_key_t *key);

/** Finds a value, searching from `node` up to the root. NULL if unset. */
PSTR_API void *pstrhttp_lookup(
    const pstrhttp_node_t *node, const pstrhttp_key_t *key
);

/** Adds the full path pattern of `node` to the end of `out`: the prefixes of
    the nodes above it and its own, joined with `/` (`/api/users/:id`), and
    `/` for the root. Also during initialization, so a module can find out
    where it was mounted and make links to its routes.
    Errors: EINVAL, ENOMEM.
*/
PSTR_API int pstrhttp_node_path(const pstrhttp_node_t *node, pstring_t *out);

/** Finds a value, searching the per-request values first, then from the
    matched route (or the root) up to the root. NULL if unset.
*/
PSTR_API void *pstrhttp_get(pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key);

/** Sets a per-request value, such as the user found by a guard. */
PSTR_API int pstrhttp_ctx_set(
    pstrhttp_ctx_t *ctx, const pstrhttp_key_t *key, void *value
);

/** Calls `fn(value)` when the exchange ends, whatever way it ends: the
    response was sent (or handed to the backend's library), the client left
    in the middle of the body, or shutdown cancelled it. Hooks don't run in
    the last two cases, so this is the place to close files, remove
    temporary ones and release locks.

    Callable from hooks, handlers and body callbacks, any number of times;
    the last value added is released first. Values in the arena and those of
    `pstrhttp_get` are still valid then, and if `value` refers to `ctx`,
    `pstrhttp_aborted` tells whether the exchange was cut short. A response
    can't be changed anymore.

    `fn` runs on the thread that ends the exchange: an I/O thread, which it
    must not block, or the caller of `pstrhttp_stream_end` or (after a
    cancellation) `pstrhttp_resume`. A WebSocket handshake ends after the
    `open` callback. If this call fails, `fn` is called right away, so
    ownership always passes to the server.
    Errors: EINVAL, ENOMEM.
*/
PSTR_API int pstrhttp_defer(
    pstrhttp_ctx_t *ctx, pstrhttp_free_fn *fn, void *value
);

/** Group: Context */

/** Returns the server that runs the exchange. */
PSTR_API pstrhttp_t *pstrhttp_server(pstrhttp_ctx_t *ctx);

/** Returns the matched route, or NULL if none matched. */
PSTR_API const pstrhttp_node_t *pstrhttp_route_of(pstrhttp_ctx_t *ctx);

/** Returns the name of the matched route, or NULL. */
PSTR_API const char *pstrhttp_route_name(pstrhttp_ctx_t *ctx);

/** Returns an arena allocator that is cleared after the exchange. */
PSTR_API allocator_t *pstrhttp_arena(pstrhttp_ctx_t *ctx);

/** Returns a unique ID of the exchange. An `X-Request-Id` header of up
    to 64 characters from `[A-Za-z0-9._:-]` is used when present, otherwise
    16 hex digits are generated.
*/
PSTR_API const pstring_t *pstrhttp_request_id(pstrhttp_ctx_t *ctx);

/** Writes to the server log, prefixed with the request ID. */
PSTR_API void pstrhttp_log(
    pstrhttp_ctx_t *ctx, int level, const char *format, ...
);

/** Group: Request */

/** Returns the method as a `pstrhttp_method` bit. */
PSTR_API unsigned pstrhttp_method(pstrhttp_ctx_t *ctx);

/** Returns the method as sent by the client. */
PSTR_API const pstring_t *pstrhttp_method_name(pstrhttp_ctx_t *ctx);

/** Returns the request target as sent by the client. */
PSTR_API const pstring_t *pstrhttp_url(pstrhttp_ctx_t *ctx);

/** Returns the decoded and normalized path used for routing. */
PSTR_API const pstring_t *pstrhttp_path(pstrhttp_ctx_t *ctx);

/** Returns the client address, as text (see `PSTRHTTP_OPT_TRUST_PROXY`). */
PSTR_API const pstring_t *pstrhttp_remote_addr(pstrhttp_ctx_t *ctx);

/** Returns non-zero if the connection uses TLS, or with
    `PSTRHTTP_OPT_TRUST_PROXY`, if the proxy says the request did. */
PSTR_API int pstrhttp_is_secure(pstrhttp_ctx_t *ctx);

/** Returns a path parameter, or NULL. */
PSTR_API const pstring_t *pstrhttp_param(pstrhttp_ctx_t *ctx, const char *name);

/** Parses a path parameter as a decimal integer. `out` is only written
    on success.
    Errors: ENOENT (missing), EINVAL (not an integer), ERANGE.
*/
PSTR_API int pstrhttp_param_int(
    pstrhttp_ctx_t *ctx, const char *name, int64_t *out
);

/** Returns the `index`-th value of a query parameter, or NULL.
    Parameters can repeat: `?tag=a&tag=b`.
*/
PSTR_API const pstring_t *pstrhttp_query(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
);

/** Returns the `index`-th value of a header, or NULL.
    Header names are case-insensitive.
*/
PSTR_API const pstring_t *pstrhttp_header(
    pstrhttp_ctx_t *ctx, const char *name, size_t index
);

/** Visits the request headers in the order received.
    Stops and returns the callback's result when it is non-zero.
*/
PSTR_API int pstrhttp_header_each(
    pstrhttp_ctx_t *ctx,
    int (*fn)(const pstring_t *name, const pstring_t *value, void *user),
    void *user
);

/** Returns a request cookie, or NULL. */
PSTR_API const pstring_t *pstrhttp_cookie(
    pstrhttp_ctx_t *ctx, const char *name
);

/** Returns the buffered request body. Empty for streamed bodies. */
PSTR_API const pstring_t *pstrhttp_body(pstrhttp_ctx_t *ctx);

/** Returns the token of an `Authorization: Bearer` header, or NULL.
    The scheme is case-insensitive and the token must be a b64token
    (RFC 6750); NULL as well if there are several `Authorization` headers.
    Compare it with `pstrhttp_secure_equal`.
*/
PSTR_API const pstring_t *pstrhttp_bearer(pstrhttp_ctx_t *ctx);

/** Returns non-zero if the client has disconnected, or shutdown gave up
    on the exchange (see `pstrhttp_stop`). Long handlers and deferred work
    should check it and stop early. A suspended exchange still needs its
    `pstrhttp_resume`, but nothing more runs and nothing is sent.
    A backend may only notice a disconnection once the exchange runs
    again: libmicrohttpd doesn't watch suspended connections. The built-in
    HTTP/1.1 server does, and takes a client that shut down its sending
    side for one that left.
*/
PSTR_API int pstrhttp_aborted(pstrhttp_ctx_t *ctx);

/** Group: Response */

/** Sets the response status. The default is 200. */
PSTR_API void pstrhttp_status(pstrhttp_ctx_t *ctx, int status);

/** Returns the response status. */
PSTR_API int pstrhttp_get_status(pstrhttp_ctx_t *ctx);

/** Sets a response header, replacing previous values.
    Names must be tokens; values with control characters other than tab
    (CR, LF and NUL among them) are rejected (EINVAL). So are
    `Content-Length` and `Transfer-Encoding`, which the server sets.
*/
PSTR_API int pstrhttp_set_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
);

/** Adds a response header, keeping previous values. */
PSTR_API int pstrhttp_add_header(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
);

/** Removes a response header. */
PSTR_API int pstrhttp_remove_header(pstrhttp_ctx_t *ctx, const char *name);

/** Returns the response body, empty by default.
    Append to it with the pstring API. Not sent while a file body from
    `pstrhttp_send_fd` is set.
*/
PSTR_API pstring_t *pstrhttp_res_body(pstrhttp_ctx_t *ctx);

/** Sets the status, `Content-Type` and body. A NULL `type` means
    `text/plain; charset=utf-8`. Returns `PSTRHTTP_END`, or a negative
    errno code, so a handler can `return pstrhttp_send(...);`.
*/
PSTR_API int pstrhttp_send(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *type,
    const char *data,
    size_t length
);

/** Responds with a redirect (301, 302, 303, 307 or 308).
    Returns `PSTRHTTP_END`, or a negative errno code.
*/
PSTR_API int pstrhttp_redirect(
    pstrhttp_ctx_t *ctx, int status, const char *location
);

/** Responds with a file, supporting ranges and conditional requests.
    `path` must not come from the request: use `pstrhttp_static` for that.
    Sets `ETag` (strong, from size and modification time),
    `Last-Modified`, `Accept-Ranges` and a `Content-Type` from the
    extension, and answers 304 to a matching `If-None-Match` (else
    `If-Modified-Since`) on GET and HEAD. A GET with one byte range gets
    206, or 416 if it can't be satisfied; several ranges, or an `If-Range`
    that doesn't match, get the whole file. Of the flags,
    `PSTRHTTP_FILE_DOWNLOAD` and `PSTRHTTP_FILE_IMMUTABLE` apply.
    Returns `PSTRHTTP_END`, or a negative errno code (`-ENOENT`, `-EISDIR`).
*/
PSTR_API int pstrhttp_send_file(
    pstrhttp_ctx_t *ctx, const char *path, unsigned flags
);

/** Responds with `length` bytes of `fd`, starting at `offset`, keeping
    the status and setting `Content-Type` if `type` isn't NULL. The
    descriptor is closed after the exchange, also on failure, or when a
    later `pstrhttp_send` or an error replaces the body. It must be a
    regular file: backends may send it with `sendfile`.
    Returns `PSTRHTTP_END`, or a negative errno code.
*/
PSTR_API int pstrhttp_send_fd(
    pstrhttp_ctx_t *ctx,
    int fd,
    int64_t offset,
    int64_t length,
    const char *type
);

/** Responds with the first `length` bytes of `fd`, supporting ranges: a GET
    with one byte range gets 206, or 416 if it can't be satisfied. The rest is
    like `pstrhttp_send_fd`, except that the status becomes 200. For files
    without a name, or with an `ETag` of their own: set it before, with
    `pstrhttp_etag`. An `If-Range` only matches if that is strong and the same.
    Returns `PSTRHTTP_END`, or a negative errno code.
*/
PSTR_API int pstrhttp_send_fd_range(
    pstrhttp_ctx_t *ctx, int fd, int64_t length, const char *type
);

/** Sets `Content-Disposition`, so that browsers save the response as a file.
    `name` is UTF-8 and can have any characters; only what follows the last
    `/` is used.
    Errors: EINVAL, ENOMEM.
*/
PSTR_API int pstrhttp_attachment(pstrhttp_ctx_t *ctx, const char *name);

/** Sets `ETag`, and answers 304 if a GET or HEAD request has it in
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
*/
PSTR_API int pstrhttp_etag(pstrhttp_ctx_t *ctx, const char *etag);

/** Cookie attributes. */
enum pstrhttp_cookie_flags {
    PSTRHTTP_COOKIE_SECURE = 1u << 0,
    PSTRHTTP_COOKIE_HTTPONLY = 1u << 1,
    PSTRHTTP_COOKIE_LAX = 1u << 2,    /**< SameSite=Lax */
    PSTRHTTP_COOKIE_STRICT = 1u << 3, /**< SameSite=Strict */
    PSTRHTTP_COOKIE_NONE = 1u << 4,   /**< SameSite=None, requires SECURE */
};

/** A cookie for `pstrhttp_set_cookie`. */
struct pstrhttp_cookie {
    const char *name;
    const char *value;
    const char *path;   /**< NULL for "/" */
    const char *domain; /**< NULL for the request host only */
    int64_t maxAge;     /**< Seconds, 0 for a session cookie, < 0 deletes */
    unsigned flags;     /**< `pstrhttp_cookie_flags` */
};

/** Adds a `Set-Cookie` header. */
PSTR_API int pstrhttp_set_cookie(
    pstrhttp_ctx_t *ctx, const struct pstrhttp_cookie *cookie
);

/** Group: Errors */

/** Fails the exchange with an HTTP status and a message for the client,
    formatted into the arena. ERROR hooks decide how it is rendered; by
    default it is sent as plain text.
    Returns `PSTRHTTP_ERROR`: `return pstrhttp_throw(ctx, 404, "No user");`
*/
PSTR_API int pstrhttp_throw(
    pstrhttp_ctx_t *ctx, int status, const char *format, ...
);

/** In ERROR hooks: returns the status of the failure, 500 for errno
    results. Writes the message (NULL for errno results) and the errno
    code (0 for `pstrhttp_throw`) to the outputs that aren't NULL.
*/
PSTR_API int pstrhttp_error(
    pstrhttp_ctx_t *ctx, const pstring_t **message, int *errnum
);

/** Group: Deferred responses and streaming */

/** Suspends the exchange so it can be finished later, from any thread.
    The server thread moves on to other connections.
    Returns `PSTRHTTP_PENDING`: `return pstrhttp_suspend(ctx);`
*/
PSTR_API int pstrhttp_suspend(pstrhttp_ctx_t *ctx);

/** Resumes a suspended exchange with the result the suspended step would
    have returned, and the pipeline continues on a server thread.
    Callable from any thread, once per suspension, also after the
    exchange was cancelled by shutdown (then it only releases `ctx`).
    Never fails and never allocates, so it is safe on error paths.
*/
PSTR_API void pstrhttp_resume(pstrhttp_ctx_t *ctx, int result);

/** Makes the response a stream, from a handler or hook (calling it
    again returns the same stream). The status and headers are sent once
    the pipeline is done, then the queued data as it comes, with chunked
    encoding (`pstrhttp_dispatch` collects it all). Another body set
    afterwards (`pstrhttp_send`, an error response) replaces the stream:
    writes then fail with EPIPE, and `pstrhttp_stream` with EBUSY.

    The context stays valid until both the response was sent and
    `pstrhttp_stream_end` was called; `pstrhttp_close` waits for that.
    Returns NULL and sets errno on failure (EINVAL past the AFTER hooks).
*/
PSTR_API pstrhttp_stream_t *pstrhttp_stream(pstrhttp_ctx_t *ctx);

/** Queues a copy of `data` on a stream. Callable from any thread, but
    one at a time (writes, events and `pstrhttp_stream_end` of a stream
    must not overlap). The queue holds up to 64 writes and 1 MiB; a write
    to an empty queue is always taken. Data written during the pipeline
    is sent after it, so a handler that writes more gets EAGAIN.
    Errors: "EAGAIN (queue full: the notify callback runs once there is
    room), EPIPE (the client disconnected, shutdown closed the stream or
    an error response replaced it), EINVAL (after `pstrhttp_stream_end`),
    ENOMEM."
*/
PSTR_API int pstrhttp_stream_write(
    pstrhttp_stream_t *stream, const char *data, size_t length
);

/** Queues one Server-Sent Event, like `pstrhttp_stream_write`. `event`
    and `id` may be NULL, and must not contain line breaks (EINVAL); line
    breaks in `data` become several `data:` lines. Set the Content-Type
    (`text/event-stream`) yourself.
*/
PSTR_API int pstrhttp_stream_event(
    pstrhttp_stream_t *stream,
    const char *event,
    const char *id,
    const char *data
);

/** Sets a callback, run on a server thread when the queue has room again
    after EAGAIN, or once when the stream is cut short (the client
    disconnected, shutdown, or an error response replaced it; then
    `pstrhttp_aborted` is true and writes fail with EPIPE). It may write
    and end the stream. With libmicrohttpd, a client leaving while
    nothing is queued is only noticed at the next write. NULL removes it.
*/
PSTR_API void pstrhttp_stream_notify(
    pstrhttp_stream_t *stream,
    void (*fn)(pstrhttp_stream_t *, void *),
    void *user
);

/** Ends the stream: the response ends after the queued data. Required
    for every stream, also after EPIPE. `stream` is invalid afterwards. */
PSTR_API void pstrhttp_stream_end(pstrhttp_stream_t *stream);

/** Group: WebSockets */

/** Types of WebSocket messages. */
enum pstrhttp_ws_type {
    PSTRHTTP_WS_TEXT = 1,
    PSTRHTTP_WS_BINARY = 2,
};

/** Name: WebSocket endpoints

    A WebSocket endpoint answers `GET` handshakes (RFC 6455, version 13,
    no body) like a route: BEFORE hooks run first, so guards, rate limits
    and `Origin` checks belong there (browsers don't apply CORS to
    WebSockets, so a cookie-authenticated endpoint must check `Origin`
    itself). Hooks may add headers to the 101, such as a chosen
    `Sec-WebSocket-Protocol`; subprotocols and extensions are not
    negotiated by the library (no compression). An AFTER hook may replace
    the 101 with another response. Malformed handshakes get 400, a plain
    request or another version 426, and backends without WebSockets 501
    (`pstrhttp_dispatch` among them; `pstrhttp_open` refuses a tree with
    WebSocket endpoints on such a backend with ENOTSUP).

    Every connection of a server is served by one thread of its own: the
    callbacks of all connections run there, one at a time, and must not
    block. Pings are answered by the library, which also pings quiet
    connections (see `limits.idleTimeoutMs`). Messages over
    `limits.maxWsMessage` close the connection with 1009, invalid text
    with 1007, protocol errors with 1002. `pstrhttp_stop` sends 1001
    (going away) to every client and drops those still open at the stop
    timeout. */

/** WebSocket callbacks, all optional. */
struct pstrhttp_ws_vt {
    /** Called after the upgrade. `ctx` is the upgrade request, whose
        values (`pstrhttp_get`) are still there, and is valid only during
        this call. Messages may be sent from here. Returns `0` to accept,
        or an errno code to close with 1008 (then `close` isn't called).
    */
    int (*open)(pstrhttp_ws_t *ws, pstrhttp_ctx_t *ctx);

    /** Called for each complete message; text is valid UTF-8. `data` is
        valid during the call. Returns `0`, or an errno code to close
        with 1011. */
    int (*message)(
        pstrhttp_ws_t *ws,
        enum pstrhttp_ws_type type,
        const char *data,
        size_t length
    );

    /** Called once when an accepted connection ends, also when the
        server closes. `code` and `reason` are the peer's close frame
        (1005 if it had no code), else ours if the peer left after it,
        else 1006 (gone without a close) or 1001 (server closing).
        `ws` is invalid after this returns. */
    void (*close)(pstrhttp_ws_t *ws, int code, const pstring_t *reason);
};

/** Adds a WebSocket endpoint at `path`. `vt` must outlive the server. */
PSTR_API pstrhttp_node_t *pstrhttp_ws(
    pstrhttp_node_t *parent, const char *path, const struct pstrhttp_ws_vt *vt
);

/** Queues a copy of a message. Callable from any thread until the
    `close` callback returns. A message to an empty queue always fits;
    otherwise the queue holds 256 messages or 1 MiB.
    Errors: "EAGAIN (queue full: try again later), EPIPE (closing or
    closed), EMSGSIZE (over `limits.maxWsMessage`), EINVAL (bad type, or
    text that isn't valid UTF-8), ENOMEM."
*/
PSTR_API int pstrhttp_ws_send(
    pstrhttp_ws_t *ws,
    enum pstrhttp_ws_type type,
    const char *data,
    size_t length
);

/** Starts the closing handshake: queued messages go out first, later
    sends fail with EPIPE, and the peer has 5 seconds to answer. Codes
    that can't be sent become 1000; the reason is cut to 123 bytes at a
    character boundary, and dropped unless valid UTF-8. Only the first
    call counts. Callable from any thread, like `pstrhttp_ws_send`. */
PSTR_API void pstrhttp_ws_close(
    pstrhttp_ws_t *ws, int code, const char *reason
);

/** Gets and sets a user pointer of the connection. */
PSTR_API void *pstrhttp_ws_data(pstrhttp_ws_t *ws);
PSTR_API void pstrhttp_ws_set_data(pstrhttp_ws_t *ws, void *data);

/** Finds a value from the endpoint node up to the root. */
PSTR_API void *pstrhttp_ws_get(pstrhttp_ws_t *ws, const pstrhttp_key_t *key);

/** Group: Security middleware */

/** Options for `pstrhttp_use_cors`. */
struct pstrhttp_cors {
    /** NULL-terminated list of origins (`https://app.example`), compared
        whole and ignoring case; "*" for any. */
    const char *const *origins;
    unsigned methods; /**< Allowed methods, 0 for those of the routes */
    /** Allowed request headers (`"Content-Type, Authorization"`), or NULL
        for only the CORS-safelisted ones. */
    const char *headers;
    const char *exposeHeaders; /**< Exposed response headers, or NULL */
    unsigned maxAge;           /**< Seconds to cache preflight results, or 0 */
    int credentials;           /**< Allow credentials, not with "*" */
};

/** Handles CORS under `node`, in a BEFORE hook. The options are copied.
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
    Errors: EINVAL (no origins, "*" with credentials, invalid values).
*/
PSTR_API int pstrhttp_use_cors(
    pstrhttp_node_t *node, const struct pstrhttp_cors *options
);

/** Adds common security headers under `node`, in an AFTER hook, to
    responses that don't have them yet (so handlers can override them):
    `X-Content-Type-Options: nosniff`,
    `Referrer-Policy: strict-origin-when-cross-origin`,
    `X-Frame-Options: SAMEORIGIN`, and on secure connections
    (`pstrhttp_is_secure`) `Strict-Transport-Security: max-age=31536000`.
    `csp` sets `Content-Security-Policy` (may be NULL); a value that isn't
    a valid header value is EINVAL.
*/
PSTR_API int pstrhttp_use_security_headers(
    pstrhttp_node_t *node, const char *csp
);

/** Limits each client to `requests` per `windowMs` under `node`, in a BEFORE hook, answering 429 with
    `Retry-After` beyond that. A client may send `requests` at once, then
    one every `windowMs / requests`. A client is an IPv4 address or an IPv6
    /64 (of `pstrhttp_remote_addr`), as a single computer can use every
    address in the latter. Nested limits all apply, each with
    its own count. Each limit tracks up to 65536 clients; when that
    fills up, the ones closest to their full allowance are forgotten
    first. Both arguments must be non-zero (EINVAL).
*/
PSTR_API int pstrhttp_use_rate_limit(
    pstrhttp_node_t *node, unsigned requests, unsigned windowMs
);

/** Compares two strings in time that depends only on their lengths, for
    tokens and password hashes. Returns non-zero if they are equal; NULL
    is equal to nothing.
*/
PSTR_API int pstrhttp_secure_equal(const pstring_t *a, const pstring_t *b);

/** Group: Compression */

/** Options for `pstrhttp_use_compression`. Zero for a default. */
struct pstrhttp_compression {
    int level;        /**< 1 (fast) to 9 (small), 0 for 6, -1 for none */
    size_t minLength; /**< Smaller bodies are sent as they are, 0 for 1 KiB */
    size_t maxLength; /**< Larger ones as well, 0 for 1 MiB */
};

/** Compresses responses under `node` with gzip, if the client accepts it. The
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
    Errors: "EINVAL (invalid level), ENOMEM, ENOTSUP (the library was built
    without the `compression` option)."
*/
PSTR_API int pstrhttp_use_compression(
    pstrhttp_node_t *node, const struct pstrhttp_compression *options
);

/** Group: Testing */

/** A request header for `pstrhttp_dispatch`. */
struct pstrhttp_header {
    const char *name;
    const char *value;
};

/** A request for `pstrhttp_dispatch`. */
struct pstrhttp_request {
    const char *method; /**< "GET" when NULL */
    const char *url;
    const struct pstrhttp_header *headers;
    size_t headerCount;
    const char *body;
    size_t bodyLength;
    const char *remoteAddr; /**< "127.0.0.1" when NULL */
};

/** A response captured by `pstrhttp_dispatch`. */
struct pstrhttp_response {
    int status;
    pstring_t headers; /**< Raw header block, `Name: value\r\n` lines */
    pstring_t body;
};

/** Runs a request through the whole pipeline without a network, waiting
    for deferred and streamed responses (forever, if a suspended exchange
    is never resumed). The server must be open, but doesn't need to be
    running. `Content-Length` is added when there is a body and neither it
    nor `Transfer-Encoding` is given. `out->headers` holds the response
    headers and `Content-Length`; HEAD responses have no body. Free `out`
    with `pstrhttp_response_free`.
*/
PSTR_API int pstrhttp_dispatch(
    pstrhttp_t *srv,
    const struct pstrhttp_request *req,
    struct pstrhttp_response *out
);

/** Returns the first value of a header in a captured response, or NULL. */
PSTR_API const char *pstrhttp_response_header(
    const struct pstrhttp_response *res, const char *name, size_t *length
);

/** Frees a response captured by `pstrhttp_dispatch`. */
PSTR_API void pstrhttp_response_free(struct pstrhttp_response *res);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_H */
