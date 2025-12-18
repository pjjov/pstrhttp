/*  pstrhttp -- Pstring wrapper for libmicrohttpd

    Copyright 2025 Предраг Јовановић
    SPDX-FileCopyrightText: 2025 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#ifndef PSTRING_HTTP_H
#define PSTRING_HTTP_H

#include <stddef.h>

#ifndef PSTR_INLINE
    #define PSTR_INLINE static inline
#endif

#ifndef PSTR_API
    #define PSTR_API
#endif

typedef struct pstrhttp_t pstrhttp_t;

typedef struct allocator_t allocator_t;
typedef struct pstring_t pstring_t;
typedef struct pstrdict_t pstrdict_t;

enum pstrhttp_method {
    PSTRHTTP_UNKNOWN = 0,
    PSTRHTTP_HEAD    = 1 << 0,
    PSTRHTTP_GET     = (1 << 1) | PSTRHTTP_HEAD,
    PSTRHTTP_POST    = 1 << 2,
    PSTRHTTP_PUT     = 1 << 3,
    PSTRHTTP_PATCH   = 1 << 4,
    PSTRHTTP_DELETE  = 1 << 5,
};

typedef struct pstrhttp_res_t {
    /** HTTP status code of the response, determined from
        route's return value if not explicitly set by the user.
    **/
    int status;

    /** HTTP headers to send. **/
    pstrdict_t *headers;

    /** The body of the response. **/
    pstring_t *body;

    /** File to use as the body of the response.
        If file is not found, original `body` will be sent.
    **/
    const char *path;

    /** This pointer can be used freely by the user.
        It's value will always be `NULL` at the start of the request.
    **/
    void *user;
} pstrhttp_res_t;

typedef struct pstrhttp_req_t {
    /** Unmodified URL path of the request. **/
    const pstring_t *url;

    /** HTTP method of the request. **/
    int method;

    /** URL path parameters. **/
    const pstrdict_t *params;

    /** URL query parameters. **/
    const pstrdict_t *query;

    /** Request HTTP headers. **/
    const pstrdict_t *headers;

    /** The body of the request. **/
    const pstring_t *body;

    /** This pointer can be used freely by the user.
        It's value will always be `NULL` at the start of the request.
    **/
    void *user;
} pstrhttp_req_t;

/** Route handling callback. **/
typedef int (pstrhttp_route_fn)(
    pstrhttp_req_t *request,
    pstrhttp_res_t *response
);

/** Server options. **/
struct pstrhttp_opt {
    /** Socket port. **/
    int port;

    /** Listening socket to use. (overrides port option) **/
    int socket;

    /** Flags for starting a MHD_Daemon. **/
    int daemonFlags;

    /** Custom allocator to use. **/
    allocator_t *allocator;

    /** Route called before receiving request body and routing the URL.
        If `PSTRING_FALSE` is returned, the generated response is sent
        without routing or receiving the request body.
    **/
    pstrhttp_route_fn *authRoute;

    /** Route called if no matching route is found for requested URL. **/
    pstrhttp_route_fn *defaultRoute;

    /** Route called before sending the response. **/
    pstrhttp_route_fn *finishRoute;
};

/** Opens HTTP server socket using provided options. **/
PSTR_API pstrhttp_t *pstrhttp_open(struct pstrhttp_opt *options);

/** Closes the previously opened `server`, if not `NULL`. **/
PSTR_API void pstrhttp_close(pstrhttp_t *server);

/** Adds a `handler` for URL `path` of the `server`.
    Parameter `mask` can be used to silence unwanted HTTP methods.
    Possible error codes: PSTRING_EINVAL, PSTRING_ENOMEM.
**/
PSTR_API int pstrhttp_route(
    pstrhttp_t *server,
    const char *path,
    int mask,
    pstrhttp_route_fn *handler
);

/** Returns an empty string buffer that is allocated for the duration of
    the HTTP exchange. Buffers are reused for following exchanges.
**/
PSTR_API pstring_t *pstrhttp_buffer(pstrhttp_res_t *res);

/** Returns a string buffer with contents of `str` that is allocated
    for the duration of the HTTP exchange. If `length` is zero, `str`
    is treated as a null-terminated string.
**/
PSTR_API pstring_t *pstrhttp_string(
    pstrhttp_res_t *res,
    const char *str,
    size_t length
);

/** Gets HTTP header key-value pair of the request.
    Possible error codes: PSTRING_EINVAL.
**/
PSTR_API const char *pstrhttp_get_header(
    pstrhttp_req_t *req,
    const char *key
);

/** Gets URL query parameter of the request.
    Possible error codes: PSTRING_EINVAL.
**/
PSTR_API const char *pstrhttp_get_query(
    pstrhttp_req_t *req,
    const char *key
);

/** Gets URL path parameter of the request.
    Possible error codes: PSTRING_EINVAL.
**/
PSTR_API const char *pstrhttp_get_param(
    pstrhttp_req_t *req,
    const char *key
);

/** Sets HTTP header key-value pair of the response.
    Possible error codes: PSTRING_EINVAL, PSTRING_ENOMEM.
**/
PSTR_API int pstrhttp_set_header(
    pstrhttp_res_t *res,
    const char *key,
    const char *value
);

#endif
