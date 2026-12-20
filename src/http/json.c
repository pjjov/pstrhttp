/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  JSON helpers over pstring-serde. */

#include "core/ctx.h"
#include "http/response.h"
#include "proto/syntax.h"

#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/encoding.h>
#include <pstring/format.h>
#include <pstring/http/json.h>
#include <pstring/transform.h>
#include <pstring/unicode.h>
#include <string.h>

/* `application/json` or `application/<anything>+json`, with or without
   parameters, ignoring case. */
static bool is_json(const pstring_t *type) {
    const char *buf = pstrbuf(type);
    size_t end = 0;

    while (end < pstrlen(type) && buf[end] != ';'
           && !pstrhttp__is_space(buf[end]))
        end++;

    if (pstrhttp__same(buf, end, "application/json"))
        return true;
    return end > 17 && pstrhttp__same(buf, 12, "application/")
        && pstrhttp__same(buf + end - 5, 5, "+json");
}

PSTR_API int pstrhttp_json_body(
    pstrhttp_ctx_t *ctx, pserde_fn fn, void *value
) {
    const pstring_t *type;
    pf_stream_t stream;
    pserde_t s;
    int rc;

    if (!ctx || !fn || !value)
        return -EINVAL;

    type = pstrhttp_header(ctx, "Content-Type", 0);
    if (!type || !is_json(type))
        return pstrhttp_throw(ctx, 415, "Expected application/json");

    rc = pf_stream_memory(
        &stream, pstrbuf(&ctx->body), pstrlen(&ctx->body), false, NULL
    );
    if (rc)
        return -ENOMEM;

    rc = pserde_init(&s, "json", PSERDE_LOAD, &stream);
    if (rc) {
        pf_stream_close(&stream);
        return rc < 0 ? rc : -rc;
    }

    s.allocator = pstrhttp__ctx_arena(ctx);
    rc = pserde_run(&s, fn, value);

    if (rc == PSTRING_ENOMEM) {
        rc = -ENOMEM;
    } else if (rc) {
        /* Nothing partly loaded is left to the caller. */
        pserde_release(fn, value, pstrhttp__ctx_arena(ctx));
        if (pstrlen(&s.message))
            pstrhttp_throw(
                ctx, 400, "%.*s", (int)pstrlen(&s.message), pstrbuf(&s.message)
            );
        else
            pstrhttp_throw(ctx, 400, "Invalid JSON body");
        rc = PSTRHTTP_ERROR;
    }

    pserde_free(&s);
    pf_stream_close(&stream);
    return rc ? rc : PSTRHTTP_NEXT;
}

PSTR_API int pstrhttp_json_send(
    pstrhttp_ctx_t *ctx, int status, pserde_fn fn, const void *value
) {
    pstring_t *body;
    int rc;

    if (!ctx || !fn || status < 100 || status > 599)
        return -EINVAL;

    pstrhttp__body_reset(ctx);
    body = &ctx->resBody;
    rc = pserde_save_buffer("json", body, fn, value);
    if (rc)
        return rc < 0 ? rc : -rc;

    rc = pstrhttp_set_header(ctx, "Content-Type", "application/json");
    if (rc)
        return -rc;

    pstrhttp_status(ctx, status);
    return PSTRHTTP_END;
}

PSTR_API int pstrhttp_json_errors(pstrhttp_ctx_t *ctx) {
    const pstring_t *message;
    pstring_t text, *body;
    const char *reason;
    int status, rc;

    status = pstrhttp_error(ctx, &message, NULL);
    if (!status)
        return PSTRHTTP_NEXT;

    reason = pstrhttp__reason(status);
    if (message)
        text = *message;
    else
        pstrwrap(&text, (char *)reason, 0, 0);

    pstrhttp__body_reset(ctx);
    body = &ctx->resBody;
    rc = pstrfmt(body, "{\"status\":%d,\"message\":\"", status);
    if (!rc && pstrisutf8(&text) != PSTRING_TRUE)
        pstrwrap(&text, (char *)reason, 0, 0);
    if (!rc)
        rc = pstrenc_json(body, &text);
    if (!rc)
        rc = pstrcats(body, "\"}", 2);
    if (!rc)
        rc = pstrhttp_set_header(ctx, "Content-Type", "application/json");
    if (rc)
        return PSTRHTTP_NEXT; /* Leave it to the default rendering */

    pstrhttp_status(ctx, status);
    return PSTRHTTP_END;
}
