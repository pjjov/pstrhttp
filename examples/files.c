/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  A directory on the web, with uploads from an HTML form.

        ./files DIR [PORT]
        curl -F file=@photo.jpg http://127.0.0.1:8080/upload

    Shows static files (with ranges, conditional requests and index pages),
    multipart bodies, per-request values and redirects. */

#include <allocator.h>
#include <cpolyfill/atomic.h>
#include <cpolyfill/io.h>
#include <cpolyfill/signal.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <pstring/http.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UPLOAD_MAX ((size_t)10 << 20)

static const char page
    [] = "<!doctype html><title>Files</title>"
         "<form method=post action=/upload enctype=multipart/form-data>"
         "<input type=file name=file required> <button>Upload</button></form>";

/* The file being received. Its data is in the arena of the exchange, so a
   client that leaves halfway needs no cleanup. */
struct upload {
    pstring_t data;
    const char *extension;
    int complete;
};

PSTRHTTP_KEY(static, UPLOAD, "upload");
PSTRHTTP_KEY(static, DIRECTORY, "directory");

static PF_ATOMIC(unsigned) uploads;

/* The name a client sends is never used as a path. Only an extension from
   this list is kept, so that browsers show the file, and never as a page
   with scripts. */
static const char *safe_extension(const pstring_t *filename) {
    static const char *const known[] = {
        ".jpg", ".png", ".gif", ".webp", ".pdf", ".txt", ".zip",
    };
    size_t length = pstrlen(filename);

    for (size_t i = 0; i < sizeof(known) / sizeof(*known); i++) {
        size_t n = strlen(known[i]);
        if (length > n
            && memcmp(pstrbuf(filename) + length - n, known[i], n) == 0)
            return known[i];
    }
    return ".bin";
}

/* Gets the body piece by piece, on an I/O thread: it must not block, so the
   file is written later, by the handler. */
static int on_part(
    pstrhttp_ctx_t *ctx,
    const struct pstrhttp_part *part,
    const char *data,
    size_t length
) {
    struct upload *up = pstrhttp_get(ctx, &UPLOAD);

    if (!part || !part->filename || !pstrequals(part->name, "file", 0))
        return 0; /* The end of the body, or another field */
    if (!up) {
        up = zallocate(pstrhttp_arena(ctx), sizeof(*up));
        if (!up || pstralloc(&up->data, length, pstrhttp_arena(ctx))
            || pstrhttp_ctx_set(ctx, &UPLOAD, up))
            return ENOMEM;
        up->extension = safe_extension(part->filename);
    }
    if (length && up->complete)
        return EINVAL; /* One file at a time */
    up->complete = !length;
    return length && pstrcatb(&up->data, data, length) ? ENOMEM : 0;
}

static int upload(pstrhttp_ctx_t *ctx) {
    struct upload *up = pstrhttp_get(ctx, &UPLOAD);
    const char *dir = pstrhttp_get(ctx, &DIRECTORY);
    char path[1024], url[64];
    int n;

    if (!up)
        return pstrhttp_throw(ctx, 400, "The form has no file");

    snprintf(
        url,
        sizeof(url),
        "/files/%lld-%u%s",
        (long long)pf_time_ns(),
        PF_ATOMIC_FETCH_ADD(&uploads, 1),
        up->extension
    );
    n = snprintf(path, sizeof(path), "%s/%s", dir, url + strlen("/files/"));
    if (n < 0 || (size_t)n >= sizeof(path))
        return -ENAMETOOLONG;
    if (pf_write_file(path, pstrbuf(&up->data), pstrlen(&up->data), 0))
        return pstrhttp_throw(ctx, 500, "Can't store the file");

    /* 303: the browser continues with a GET. */
    return pstrhttp_redirect(ctx, 303, url);
}

static int form(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(
        ctx, 200, "text/html; charset=utf-8", page, sizeof(page) - 1
    );
}

static int init(pstrhttp_node_t *root, void *user) {
    pstrhttp_node_t *route;

    pstrhttp_set(root, &DIRECTORY, user, NULL);
    pstrhttp_use_security_headers(root, NULL); /* With `nosniff` */
    pstrhttp_route(root, PSTRHTTP_GET, "/", form);
    route = pstrhttp_route(root, PSTRHTTP_POST, "/upload", upload);
    pstrhttp_body_multipart(route, on_part, UPLOAD_MAX);
    pstrhttp_static(root, "/files", user, PSTRHTTP_FILE_INDEX);
    return 0;
}

static void on_log(void *user, int level, const char *message) {
    (void)user, (void)level;
    fprintf(stderr, "%s\n", message);
}

int main(int argc, char **argv) {
    struct pstrhttp_opt opt = { 0 };
    pstrhttp_t *srv;

    if (argc < 2) {
        fprintf(stderr, "usage: files DIR [PORT]\n");
        return 2;
    }
    opt.address = "127.0.0.1";
    opt.port = argc > 2 ? atoi(argv[2]) : 8080;
    opt.workers = 2; /* Opening and writing files can block */
    opt.init = init;
    opt.user = argv[1];
    opt.log = on_log;

    pf_shutdown_init(0);
    srv = pstrhttp_open(&opt);
    if (!srv || pstrhttp_start(srv)) {
        perror("files");
        pstrhttp_close(srv);
        return 1;
    }
    printf("http://127.0.0.1:%d\n", pstrhttp_port(srv));
    fflush(stdout);

    pf_shutdown_wait(NULL); /* Ctrl+C or SIGTERM */
    pstrhttp_stop(srv, 5000);
    pstrhttp_close(srv);
    pf_shutdown_done();
    return 0;
}
