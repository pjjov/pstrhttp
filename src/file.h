/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  File responses and static file trees. */

#ifndef PSTRHTTP_FILE_H
#define PSTRHTTP_FILE_H

#include <pstring/http.h>

#include <time.h>

/** Writes an IMF-fixdate (`Sun, 06 Nov 1994 08:49:37 GMT`). */
void pstrhttp__http_date(time_t t, char out[64]);

/** Responds with the file open as `fd` (taken, closed on failure):
    validators, conditional and range requests, the content type from
    `name`'s extension and the `PSTRHTTP_FILE_DOWNLOAD`/`IMMUTABLE`
    headers. Returns `PSTRHTTP_END` or a negative errno code (-EISDIR for
    directories). Used by `pstrhttp_send_file` and static trees. */
int pstrhttp__file_respond(
    pstrhttp_ctx_t *ctx, int fd, const char *name, unsigned flags
);

/** The handler of static file nodes (static.c). */
int pstrhttp__static_serve(pstrhttp_ctx_t *ctx);

#endif /* PSTRHTTP_FILE_H */
