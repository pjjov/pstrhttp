/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Content types of files, by extension.
*/

#include "http/file.h"

#include <cpolyfill/ctype.h>
#include <stdlib.h>
#include <string.h>

/* Sorted by extension, for bsearch. Text types carry a charset. */
static const struct mime {
    const char *ext;
    const char *type;
} mimes[] = {
    { "avif", "image/avif" },
    { "bmp", "image/bmp" },
    { "css", "text/css; charset=utf-8" },
    { "csv", "text/csv; charset=utf-8" },
    { "gif", "image/gif" },
    { "gz", "application/gzip" },
    { "htm", "text/html; charset=utf-8" },
    { "html", "text/html; charset=utf-8" },
    { "ico", "image/vnd.microsoft.icon" },
    { "jpeg", "image/jpeg" },
    { "jpg", "image/jpeg" },
    { "js", "text/javascript; charset=utf-8" },
    { "json", "application/json" },
    { "map", "application/json" },
    { "md", "text/markdown; charset=utf-8" },
    { "mjs", "text/javascript; charset=utf-8" },
    { "mp3", "audio/mpeg" },
    { "mp4", "video/mp4" },
    { "oga", "audio/ogg" },
    { "ogg", "audio/ogg" },
    { "ogv", "video/ogg" },
    { "otf", "font/otf" },
    { "pdf", "application/pdf" },
    { "png", "image/png" },
    { "svg", "image/svg+xml" },
    { "tar", "application/x-tar" },
    { "ttf", "font/ttf" },
    { "txt", "text/plain; charset=utf-8" },
    { "wasm", "application/wasm" },
    { "wav", "audio/wav" },
    { "webm", "video/webm" },
    { "webmanifest", "application/manifest+json" },
    { "webp", "image/webp" },
    { "woff", "font/woff" },
    { "woff2", "font/woff2" },
    { "xml", "application/xml" },
    { "zip", "application/zip" },
};

static int mime_cmp(const void *key, const void *item) {
    return strcmp(key, ((const struct mime *)item)->ext);
}

const char *pstrhttp__content_type(const char *name) {
    const char *base = strrchr(name, '/'), *dot;
    char ext[16];
    size_t n;
    const struct mime *m;

    base = base ? base + 1 : name;
    dot = strrchr(base, '.');
    if (!dot || dot == base || (n = strlen(dot + 1)) == 0 || n >= sizeof(ext))
        return "application/octet-stream";

    for (size_t i = 0; i <= n; i++) {
        ext[i] = (char)pf_tolower(dot[1 + i]);
    }
    m = bsearch(
        ext, mimes, sizeof(mimes) / sizeof(*mimes), sizeof(*mimes), mime_cmp
    );
    return m ? m->type : "application/octet-stream";
}
