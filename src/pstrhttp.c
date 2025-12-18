/*  pstrhttp -- Pstring wrapper for libmicrohttpd

    Copyright 2025 Предраг Јовановић
    SPDX-FileCopyrightText: 2025 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#include <pstring/http.h>

#include <allocator.h>
#include <allocator_std.h>
#include <microhttpd.h>
#include <pstring/pstring.h>
#include <pstring/pstrdict.h>

#ifndef _WIN32
    #include <fcntl.h>
    #include <sys/stat.h>
#endif

#include <threads.h>

#define STRING_BUFFER_COUNT 64
#define STRING_BUFFER_SIZE 1024
#define PARAM_MAX 8

#define container_of(ptr, type, member) \
    ((type *)((char *)(1 ? (ptr) : &((type *)0)->member) - offsetof(type, member)))

struct route {
    pstring_t path;
    int mask;
    pstrhttp_route_fn *handler;

    struct route *next;
};

/** HTTP request and response pair **/
struct exchange {
    int accepted;

    allocator_t *allocator;
    pstrhttp_t *server;
    struct MHD_Connection *connection;

    /* public interface */
    pstrhttp_req_t request;
    pstrhttp_res_t response;

    /* http headers */
    pstrdict_t *reqHeaders;
    pstrdict_t *resHeaders;

    /* url parameters */
    pstrdict_t *query;
    pstrdict_t *params;

    /* string allocations */
    size_t strcount;
    pstring_t strings[STRING_BUFFER_COUNT];

    /* free list */
    struct exchange *next;
};

struct pstrhttp_t {
    mtx_t lock;
    struct MHD_Daemon *daemon;
    allocator_t *allocator;

    pstrhttp_route_fn *authRoute;
    pstrhttp_route_fn *defaultRoute;
    pstrhttp_route_fn *finishRoute;
    struct route *paramRoutes;
    pstrdict_t *routes;

    struct exchange *exchangePool;
};

pstring_t *alloc_buffer(struct exchange *ex) {
    if (ex->strcount >= STRING_BUFFER_COUNT)
        return NULL;

    size_t i = ex->strcount++;
    pstrclear(&ex->strings[i]);
    return &ex->strings[i];
}

static struct exchange *alloc_exchange(pstrhttp_t *srv) {
    struct exchange *ex;

    if (!(ex = allocate(srv->allocator, sizeof(*ex))))
        return NULL;

    for (size_t i = 0; i < STRING_BUFFER_COUNT; i++)
        pstralloc(&ex->strings[i], STRING_BUFFER_SIZE, srv->allocator);

    ex->reqHeaders = pstrdict_new(NULL, srv->allocator);
    ex->resHeaders = pstrdict_new(NULL, srv->allocator);
    ex->query = pstrdict_new(NULL, srv->allocator);
    ex->params = pstrdict_new(NULL, srv->allocator);
    pstrdict_reserve(ex->reqHeaders, 32);
    pstrdict_reserve(ex->resHeaders, 32);
    pstrdict_reserve(ex->query, 32);
    pstrdict_reserve(ex->params, 32);

    ex->allocator = srv->allocator;
    ex->server = srv;
    ex->next = NULL;

    return ex;
}

static void free_exchange(struct exchange *ex) {
    for (size_t i = 0; i < STRING_BUFFER_COUNT; i++)
        pstrfree(&ex->strings[i]);

    pstrdict_free(ex->reqHeaders);
    pstrdict_free(ex->resHeaders);
    deallocate(ex->allocator, ex, sizeof(*ex));
}

static struct exchange *init_exchange(pstrhttp_t *srv) {
    struct exchange *ex;

    mtx_lock(&srv->lock);
    if ((ex = srv->exchangePool))
        srv->exchangePool = ex->next;
    mtx_unlock(&srv->lock);

    if (!ex && !(ex = alloc_exchange(srv)))
        return NULL;

    ex->accepted = PSTRING_FALSE;

    ex->strcount = 0;
    pstrdict_clear(ex->reqHeaders);
    pstrdict_clear(ex->resHeaders);
    pstrdict_clear(ex->query);
    pstrdict_clear(ex->params);

    ex->request.url = alloc_buffer(ex);
    ex->request.body = alloc_buffer(ex);
    ex->response.body = alloc_buffer(ex);
    ex->response.path = NULL;

    ex->request.headers = ex->reqHeaders;
    ex->request.query = ex->query;
    ex->request.params = ex->params;
    ex->response.headers = ex->resHeaders;

    ex->response.status = 0;
    ex->response.user = NULL;
    ex->request.user = NULL;
    return ex;
}

static void finish_exchange(void *cls) {
    struct exchange *ex = cls;
    pstrhttp_t *srv = ex->server;

    mtx_lock(&srv->lock);
    ex->next = srv->exchangePool;
    srv->exchangePool = ex;
    mtx_unlock(&srv->lock);
}

static struct MHD_Response *send_file(struct exchange *ex, const char *path) {
#ifdef _WIN32
    pstring_t *buf = alloc_buffer(ex);
    if (pstrread(buf, path))
        goto fail;

    ex->response.body = buf;
#else
    int fd = open(path, O_RDONLY);

    if (fd != -1)
        goto fail;

    struct stat sbuf;
    fstat(fd, &sbuf);
    size_t size = sbuf.st_size;

    return MHD_create_response_from_fd(size, fd);
#endif

fail:
    ex->response.status = 404;
    return NULL;
}

static int send_header(void *user, pstring_t *key, void *value) {
    struct MHD_Response *res = user;
    MHD_add_response_header(res, pstrbuf(key), pstrbuf((pstring_t *)value));
    return PSTRING_OK;
}

static enum MHD_Result send_response(struct exchange *ex) {
    pstrhttp_res_t *pres = &ex->response;
    struct MHD_Response *res = NULL;

    if (pres->path)
        res = send_file(ex, pres->path);

    if (!res) {
        res = MHD_create_response_from_buffer_with_free_callback_cls(
            pstrlen(pres->body),
            pstrbuf(pres->body),
            &finish_exchange,
            ex
        );
    }

    pstrdict_each(ex->resHeaders, send_header, res);

    enum MHD_Result result = MHD_queue_response(
        ex->connection,
        ex->response.status,
        res
    );

    MHD_destroy_response(res);
    return result;
}

static int method_from_name(const char *method) {
#define METHOD_MATCH(name) \
    if (0 == strcmp(method, #name)) \
        return PSTRHTTP_##name; \

    switch (method[0]) {
    /* clang-format off */
        case 'P':
            METHOD_MATCH(POST);
            METHOD_MATCH(PUT);
            METHOD_MATCH(PATCH);
            break;

        case 'G': METHOD_MATCH(GET);    break;
        case 'D': METHOD_MATCH(DELETE); break;
        case 'H': METHOD_MATCH(HEAD);   break;
    /* clang-format on */
    }

#undef METHOD_MATCH
    return PSTRHTTP_UNKNOWN;
}

static int insert_pair(
    struct exchange *ex,
    pstrdict_t *dict,
    const char *key,
    const char *value
) {
    pstring_t *pkey = alloc_buffer(ex);
    pstring_t *pvalue = alloc_buffer(ex);

    if (!pkey || !pvalue)
        return MHD_NO;

    pstrcats(pkey, (char *)key, 0);
    pstrcats(pvalue, (char *)value, 0);

    pstrdict_set(dict, pkey, pvalue);
    return MHD_YES;
}

static enum MHD_Result read_header(
    void *cls,
    enum MHD_ValueKind kind,
    const char *key,
    const char *value
) {
    struct exchange *ex = cls;
    return insert_pair(ex, ex->reqHeaders, key, value);
}

static enum MHD_Result read_query(
    void *cls,
    enum MHD_ValueKind kind,
    const char *key,
    const char *value
) {
    struct exchange *ex = cls;
    return insert_pair(ex, ex->query, key, value);
}

static int read_params(struct exchange *ex) {
    MHD_get_connection_values(
        ex->connection,
        MHD_HEADER_KIND,
        &read_header,
        ex
    );

    MHD_get_connection_values(
        ex->connection,
        MHD_GET_ARGUMENT_KIND,
        &read_query,
        ex
    );

    return PSTRING_OK;
}

static int accept_exchange(
    struct exchange *ex,
    struct MHD_Connection *conn,
    const char *url,
    const char *method
) {
    pstrhttp_route_fn *auth = ex->server->authRoute;
    pstrhttp_req_t *req = &ex->request;
    pstrhttp_res_t *res = &ex->response;

    ex->connection = conn;
    req->method = method_from_name(method);

    if (pstrcats((pstring_t *)req->url, url, 0))
        return PSTRING_ENOMEM;

    read_params(ex);

    if (auth && !auth(req, res))
        send_response(ex);

    ex->accepted = PSTRING_TRUE;
    return PSTRING_OK;
}

static int errno_to_http(int errno) {
    if (errno >= 100 && errno <= 599)
        return errno;

    switch (errno > 0 ? -errno : errno) {
    /* clang-format off */
    case 0:               return 200;
    case PSTRING_ENOENT:  return 404;
    case PSTRING_EINTR:   return 500;
    case PSTRING_EIO:     return 500;
    case PSTRING_ENOMEM:  return 500;
    case PSTRING_EEXIST:  return 400;
    case PSTRING_EINVAL:  return 400;
    case PSTRING_ENOSYS:  return 501;
    case PSTRING_ENODATA: return 404;
    default:              return 500;
    /* clang-format on */
    }
}

static const char *next_path_chunk(const char *path) {
    const char *next = strchr(path, '/');
    return next ? next : strchr(path, '\0');
}

static int match_path(
    pstrhttp_req_t *req,
    struct route *route,
    pstring_t *out
) {
    const char *url = pstrbuf(req->url);
    const char *patt = pstrbuf(&route->path);
    int n = 0;

    while (*url && *patt) {
        const char *nextUrl = next_path_chunk(url + 1);
        const char *nextPatt = next_path_chunk(patt + 1);

        if (patt[1] == ':') {
            pstrrange(&out[n++], NULL, patt + 2, nextPatt);
            pstrrange(&out[n++], NULL, url + 1, nextUrl);
        } else {
            size_t length = nextUrl - url;

            if (length != nextPatt - patt)
                return -1;

            if (memcmp(url, patt, length))
                return -1;
        }

        url = nextUrl;
        patt = nextPatt;
    }

    if (*url != *patt)
        return -1;

    return n;
}

static void save_path_params(struct exchange *ex, pstring_t *params, int n) {
    for (int i = 0; i < n / 2; i++) {
        pstring_t *key = alloc_buffer(ex);
        pstring_t *value = alloc_buffer(ex);

        if (!key || !value)
            return;

        pstrcat(key, &params[2 * i]);
        pstrcat(value, &params[2 * i + 1]);
        pstrdict_set(ex->params, key, value);
    }
}

static struct route *match_route(
    pstrhttp_t *srv,
    pstrhttp_req_t *req,
    struct route *route
) {
    pstring_t params[PARAM_MAX];
    int n = -1;

    for (; route; route = route->next) {
        if (!(0 == route->mask || (req->method & route->mask)))
            continue;

        if (-1 != (n = match_path(req, route, params)))
            break;
    }

    if (!route || n < 0)
        return NULL;

    struct exchange *ex = container_of(req, struct exchange, request);
    save_path_params(ex, params, n);

    return route;
}

static pstrhttp_route_fn *find_route(pstrhttp_t *srv, pstrhttp_req_t *req) {
    mtx_lock(&srv->lock);
    struct route *paramRoutes = srv->paramRoutes;
    struct route *route = pstrdict_get(srv->routes, req->url);
    mtx_unlock(&srv->lock);

    if (route && (0 == route->mask || (req->method & route->mask)))
        return route->handler;

    if ((route = match_route(srv, req, paramRoutes)))
        return route->handler;

    return srv->defaultRoute;
}

static int handle_exchange(struct exchange *ex) {
    pstrhttp_route_fn *route;
    pstrhttp_req_t *req = &ex->request;
    pstrhttp_res_t *res = &ex->response;

    if (!(route = find_route(ex->server, req)))
        return PSTRING_ENOENT;

    int result = route(req, res);

    if (res->status == 0)
        res->status = errno_to_http(result);

    if (ex->server->finishRoute)
        ex->server->finishRoute(req, res);
    return PSTRING_OK;
}

static enum MHD_Result handle_connection (
    void *cls,
    struct MHD_Connection *conn,
    const char *url,
    const char *method,
    const char *version,
    const char *data,
    size_t *size,
    void **rcls
) {
    pstrhttp_t *srv = cls;
    struct exchange *ex = *rcls;

    if (!ex && !(ex = init_exchange(srv)))
        return MHD_NO;

    if (!ex->accepted) {
        if (accept_exchange(ex, conn, url, method))
            return MHD_NO;

        *rcls = ex;
        return MHD_YES;
    }

    if (*size > 0) {
        pstrcats((pstring_t *)&ex->request.body, data, *size);
        *size = 0;
        return MHD_YES;
    }

    handle_exchange(ex);
    return send_response(ex);
}

struct pstrhttp_opt *fix_options(struct pstrhttp_opt *options) {
    if (options->port == 0)
        options->port = 8080;
    if (options->daemonFlags == 0)
        options->daemonFlags = MHD_USE_INTERNAL_POLLING_THREAD;
    if (!options->allocator)
        options->allocator = &standard_allocator;
    return options;
}

pstrhttp_t *pstrhttp_open(struct pstrhttp_opt *options) {
    struct pstrhttp_opt _options = { 0 };
    options = fix_options(options ? options : &_options);

    pstrhttp_t *srv;

    if (!(srv = allocate(options->allocator, sizeof(*srv))))
        return NULL;

    int mtx = thrd_success == mtx_init(&srv->lock, mtx_plain);
    srv->allocator = options->allocator;
    srv->exchangePool = NULL;

    srv->authRoute = options->authRoute;
    srv->defaultRoute = options->defaultRoute;
    srv->finishRoute = options->finishRoute;
    srv->paramRoutes = NULL;
    srv->routes = pstrdict_new(NULL, srv->allocator);

    srv->daemon = MHD_start_daemon(
        options->daemonFlags,
        options->port,
        NULL,
        NULL,
        handle_connection,
        srv,
        options->socket > 0 ? MHD_OPTION_LISTEN_SOCKET : MHD_OPTION_END,
        options->socket,
        MHD_OPTION_END
    );

    if (!mtx || !srv->routes || !srv->daemon) {
        pstrhttp_close(srv);
        return NULL;
    }

    return srv;
}

static int free_route(void *user, pstring_t *key, void *item) {
    pstrhttp_t *srv = user;
    struct route *route = item;

    pstrfree(&route->path);
    deallocate(srv->allocator, route, sizeof(*route));

    if (route->next)
        free_route(user, NULL, route->next);

    return PSTRING_OK;
}

void pstrhttp_close(pstrhttp_t *srv) {
    MHD_stop_daemon(srv->daemon);

    struct exchange *ex = srv->exchangePool;
    for (; ex; ex = ex->next)
        free_exchange(ex);

    free_route(srv, NULL, srv->paramRoutes);
    pstrdict_each(srv->routes, free_route, srv);

    pstrdict_free(srv->routes);
    deallocate(srv->allocator, srv, sizeof(*srv));
}

int pstrhttp_route(
    pstrhttp_t *srv,
    const char *path,
    int mask,
    pstrhttp_route_fn *fn
) {
    struct route *route;

    if (!srv || !path || !fn)
        return PSTRING_EINVAL;

    if (!(route = allocate(srv->allocator, sizeof(*route))))
        return PSTRING_ENOMEM;

    if (pstrnew(&route->path, path, 0, srv->allocator)) {
        deallocate(srv->allocator, route, sizeof(*route));
        return PSTRING_ENOMEM;
    }

    route->mask = mask;
    route->handler = fn;
    route->next = NULL;

    int hasParams = NULL != pstrchr(&route->path, ':');
    int result = PSTRING_OK;

    mtx_lock(&srv->lock);

    if (hasParams) {
        route->next = srv->paramRoutes;
        srv->paramRoutes = route;
    } else {
        result = pstrdict_insert(srv->routes, &route->path, route);
    }

    mtx_unlock(&srv->lock);

    if (result != PSTRING_OK) {
        pstrfree(&route->path);
        deallocate(srv->allocator, route, sizeof(*route));
        return PSTRING_ENOMEM;
    }

    return PSTRING_OK;
}

pstring_t *pstrhttp_buffer(pstrhttp_res_t *res) {
    if (!res)
        return NULL;

    struct exchange *xchg = container_of(res, struct exchange, response);
    return alloc_buffer(xchg);
}

pstring_t *pstrhttp_string(
    pstrhttp_res_t *res,
    const char *str,
    size_t length
) {
    if (!res || (!str && length > 0))
        return NULL;

    pstring_t *buffer = pstrhttp_buffer(res);
    if (buffer && length > 0)
        pstrcats(buffer, str, length);

    return buffer;
}

const char *pstrhttp_get_header(
    pstrhttp_req_t *req,
    const char *key
) {
    pstring_t *value = pstrdict_gets(req->headers, key, 0);
    return value ? pstrbuf(value) : NULL;
}

const char *pstrhttp_get_query(
    pstrhttp_req_t *req,
    const char *key
) {
    pstring_t *value = pstrdict_gets(req->query, key, 0);
    return value ? pstrbuf(value) : NULL;
}

const char *pstrhttp_get_param(
    pstrhttp_req_t *req,
    const char *key
) {
    pstring_t *value = pstrdict_gets(req->params, key, 0);
    return value ? pstrbuf(value) : NULL;
}

int pstrhttp_set_header(
    pstrhttp_res_t *res,
    const char *key,
    const char *value
) {
    if (!res || !key || !value)
        return PSTRING_EINVAL;

    pstring_t *pkey = pstrhttp_buffer(res);
    pstring_t *pvalue = pstrhttp_buffer(res);

    if (!pkey || !pvalue)
        return PSTRING_ENOMEM;

    pstrcats(pkey, key, 0);
    pstrcats(pvalue, value, 0);
    return pstrdict_set(res->headers, pkey, pvalue);
}
