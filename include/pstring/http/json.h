/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  JSON bodies through pstring-serde.

    Installed when the library is built with the `json` option; link
    `pstring-serde` as well. The same `pserde_fn` that describes a struct
    loads it from a request and saves it into a response:

    ```c
    static int user_fields(pserde_t *s, void *value) {
        struct user *u = value;
        return pserde_pstring(s, "name", &u->name)
            || pserde_int_range(s, "age", 0, 200, &u->age);
    }

    static int create_user(pstrhttp_ctx_t *ctx) {
        struct user u = { 0 };
        int rc = pstrhttp_json_body(ctx, user_fields, &u);
        if (rc != PSTRHTTP_NEXT)
            return rc; // 400 or 415, already described
        ...
        rc = pstrhttp_json_send(ctx, 201, user_fields, &u);
        pserde_release(user_fields, &u, pstrhttp_arena(ctx));
        return rc;
    }
    ```
*/

#ifndef PSTRING_HTTP_JSON_H
#define PSTRING_HTTP_JSON_H

#include <pstring/http.h>
#include <pstring/serde.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Loads `value` from the buffered request body. Arrays and new strings
    are allocated from the exchange arena, but a string that is already
    owned, such as a zero-initialized `pstring_t`, keeps its allocator:
    after success, release `value` with `pserde_release(fn, value,
    pstrhttp_arena(ctx))`. On failure it is released already.
    Returns `PSTRHTTP_NEXT`, or `PSTRHTTP_ERROR` after failing the exchange
    with 415 (not `application/json`) or 400 (with the message of the first
    error and its JSON Pointer, such as `/age: expected an integer`), or a
    negative errno code.
*/
PSTR_API int pstrhttp_json_body(pstrhttp_ctx_t *ctx, pserde_fn fn, void *value);

/** Responds with `value` saved as JSON and `Content-Type:
    application/json`. Returns `PSTRHTTP_END`, or a negative errno code.
*/
PSTR_API int pstrhttp_json_send(
    pstrhttp_ctx_t *ctx, int status, pserde_fn fn, const void *value
);

/** ERROR hook that renders failures as `{"status": 404, "message": "..."}`.
    Attach it with `pstrhttp_use(node, PSTRHTTP_PHASE_ERROR,
    pstrhttp_json_errors)`.
*/
PSTR_API int pstrhttp_json_errors(pstrhttp_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PSTRING_HTTP_JSON_H */
