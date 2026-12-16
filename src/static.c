/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Static file trees (`pstrhttp_static`).

    The router captures what follows the node's prefix as `path`, a slice
    of the normalized request path: `..` and `.` are resolved and empty
    segments dropped before routing, so it can't climb above the prefix.
    On top of that:

    - segments starting with `.` are 404 unless PSTRHTTP_FILE_DOTFILES;
    - `\` and `:` are refused in names (separators and stream syntax on
      Windows), and so is NUL (the normalizer already rejects it);
    - without PSTRHTTP_FILE_SYMLINKS the file is resolved with realpath,
      must lie inside the resolved directory, and the resolved path is
      what gets opened; a symlink swapped in between the two calls can
      still win that race, which PSTRHTTP_FILE_SYMLINKS doesn't guard
      against at all;
    - directories serve `index.html` with PSTRHTTP_FILE_INDEX, after a
      301 to the URL with a trailing slash so relative links work, and
      are 404 otherwise.

    Files that don't exist or can't be read are 404 (no difference is
    leaked); other errors are 500.
*/

#include "internal.h"

#include <cpolyfill/fs.h>
#include <cpolyfill/io.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Checks the captured path; returns false for a 404. */
static bool allowed(const pstring_t *rest, unsigned flags) {
    const char *s = pstrbuf(rest);
    size_t n = pstrlen(rest);

    for (size_t i = 0; i < n; i++) {
        bool segmentStart = i == 0 || s[i - 1] == '/';

        if (s[i] == '\\' || s[i] == ':' || s[i] == '\0')
            return false;
        if (segmentStart && s[i] == '.' && !(flags & PSTRHTTP_FILE_DOTFILES))
            return false;
    }
    return true;
}

/* Errors that mean "no such file" to the client. */
static bool not_found(int error) {
    return error == ENOENT || error == ENOTDIR || error == EACCES
        || error == ELOOP || error == ENAMETOOLONG || error == EISDIR;
}

/* Returns true if `path` is `root` or below it. */
static bool inside(const char *root, const char *path) {
    size_t n = strlen(root);

    if (strncmp(root, path, n) != 0)
        return false;
    /* `/srv/www` contains `/srv/www/a`, not `/srv/www2`; `/` contains
       everything. */
    return path[n] == '\0' || pf_path_is_sep(path[n])
        || (n && pf_path_is_sep(root[n - 1]));
}

/* Opens `path` for reading, checking the symlink policy. Returns the
   descriptor, or -1 with errno set. */
static int open_checked(pstrhttp_ctx_t *ctx, const char *path, unsigned flags) {
    const pstrhttp_node_t *node = ctx->route->node;
    char *root, *real;

    if (flags & PSTRHTTP_FILE_SYMLINKS)
        return pf_open(path, PF_O_RDONLY | PF_O_CLOEXEC, 0);

    root = allocate(pstrhttp__ctx_arena(ctx), PF_PATH_MAX);
    real = allocate(pstrhttp__ctx_arena(ctx), PF_PATH_MAX);
    if (!root || !real) {
        errno = ENOMEM;
        return -1;
    }

    /* Names in the node are NUL-terminated copies. */
    if (!pf_realpath(pstrbuf(&node->dir), root) || !pf_realpath(path, real))
        return -1;
    if (!inside(root, real)) {
        errno = EACCES;
        return -1;
    }
    return pf_open(real, PF_O_RDONLY | PF_O_CLOEXEC, 0);
}

/* Percent-encodes a decoded path for `Location`. */
static int encode_path(pstring_t *out, const pstring_t *path) {
    static const char hex[] = "0123456789ABCDEF";
    const char *s = pstrbuf(path);

    for (size_t i = 0; i < pstrlen(path); i++) {
        unsigned char c = (unsigned char)s[i];
        int rc;

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || strchr("-._~!$&'()*+,;=:@/", c)) {
            rc = pstrcatb(out, (const char *)&c, 1);
        } else {
            char esc[3] = { '%', hex[c >> 4], hex[c & 15] };
            rc = pstrcatb(out, esc, 3);
        }
        if (rc)
            return ENOMEM;
    }
    return 0;
}

/* Redirects a directory to its URL with a trailing slash. The location
   is rebuilt from the normalized path, so it always starts with exactly
   one `/` and can't point to another host. */
static int add_slash(pstrhttp_ctx_t *ctx) {
    const char *target = pstrbuf(&ctx->target);
    const char *query = memchr(target, '?', pstrlen(&ctx->target));
    pstring_t location = { 0 };

    if (pstralloc(&location, pstrlen(&ctx->path) + 16, pstrhttp__ctx_arena(ctx))
        || encode_path(&location, &ctx->path) || pstrcats(&location, "/", 0))
        return -ENOMEM;

    /* The query as sent, if it is a valid header value. */
    if (query) {
        size_t n = pstrlen(&ctx->target) - (size_t)(query - target);
        if (!pstrhttp__check_value(query, n) && pstrcatb(&location, query, n))
            return -ENOMEM;
    }
    return pstrhttp_redirect(ctx, 301, pstrbuf(&location));
}

/* Ends with `/` before the query: the client asked for the directory. */
static bool target_has_slash(const pstrhttp_ctx_t *ctx) {
    const char *t = pstrbuf(&ctx->target);
    const char *q = memchr(t, '?', pstrlen(&ctx->target));
    size_t n = q ? (size_t)(q - t) : pstrlen(&ctx->target);

    return n && t[n - 1] == '/';
}

int pstrhttp__static_serve(pstrhttp_ctx_t *ctx) {
    const pstrhttp_node_t *node = ctx->route->node;
    const pstring_t *rest = pstrhttp_param(ctx, "path");
    unsigned flags = node->fileFlags;
    pstring_t path = { 0 };
    pf_stat_t st;
    int fd, rc;

    if (!rest || !allowed(rest, flags))
        return pstrhttp_throw(ctx, 404, NULL);

    if (pstralloc(
            &path,
            pstrlen(&node->dir) + pstrlen(rest) + 16,
            pstrhttp__ctx_arena(ctx)
        )
        || pstrcatb(&path, pstrbuf(&node->dir), pstrlen(&node->dir))
        || pstrcats(&path, "/", 0)
        || pstrcatb(&path, pstrbuf(rest), pstrlen(rest)))
        return -ENOMEM;

    fd = open_checked(ctx, pstrbuf(&path), flags);
    if (fd < 0)
        goto failed;

    if (pf_fstat(fd, &st)) {
        rc = errno;
        pf_close(fd);
        errno = rc;
        goto failed;
    }

    if (st.type == PF_FILE_DIR) {
        pf_close(fd);
        if (!(flags & PSTRHTTP_FILE_INDEX))
            return pstrhttp_throw(ctx, 404, NULL);
        if (!target_has_slash(ctx))
            return add_slash(ctx);

        if (pstrcats(&path, "/index.html", 0))
            return -ENOMEM;
        fd = open_checked(ctx, pstrbuf(&path), flags);
        if (fd < 0)
            goto failed;
    }

    rc = pstrhttp__file_respond(ctx, fd, pstrbuf(&path), flags);
    if (rc < 0 && not_found(-rc))
        return pstrhttp_throw(ctx, 404, NULL);
    return rc;

failed:
    rc = errno;
    if (not_found(rc))
        return pstrhttp_throw(ctx, 404, NULL);
    return -rc;
}
