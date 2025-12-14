#include <pstring/http.h>

#include <allocator.h>
#include <allocator_std.h>
#include <microhttpd.h>
#include <pstring/pstring.h>
#include <pstring/pstrdict.h>

#include <threads.h>

/** HTTP request and response pair **/
struct exchange {

};

struct pstrhttp_t {
    mtx_t lock;
    struct MHD_Daemon *daemon;
    allocator_t *allocator;
};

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
    return MHD_NO;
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
    struct pstrhttp_opt _options;
    options = fix_options(options ? options : &_options);

    pstrhttp_t *srv;

    if (!(srv = allocate(options->allocator, sizeof(*srv))))
        return NULL;

    int mtx = thrd_success == mtx_init(&srv->lock, mtx_plain);
    srv->allocator = options->allocator;

    srv->daemon = MHD_start_daemon(
        options->daemonFlags,
        options->port,
        NULL,
        NULL,
        handle_connection,
        srv,
        MHD_OPTION_END
    );

    if (!mtx || !srv->daemon) {
        pstrhttp_close(srv);
        return NULL;
    }

    return srv;
}

void pstrhttp_close(pstrhttp_t *srv) {
    MHD_stop_daemon(srv->daemon);
    deallocate(srv->allocator, srv, sizeof(*srv));
}
