/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  JSON helpers over pstring-serde. */

#include "internal.h"

#include <cpolyfill/io.h>
#include <errno.h>
#include <pstring/http/json.h>
#include <pstring/unicode.h>
#include <string.h>

/* `application/json` or `application/<anything>+json`, with or without
   parameters, ignoring case. */
static bool is_json(const pstring_t *type) {
    const char *buf = pstrbuf(type);
    size_t end = 0;
    pstring_t media, prefix, suffix;

    while (end < pstrlen(type) && buf[end] != ';' && buf[end] != ' '
           && buf[end] != '\t')
        end++;

    pstrwrapb(&media, (char *)buf, end, end);
    if (pstrhttp__casecmp(&media, "application/json", 16))
        return true;
    if (end <= 17)
        return false;

    pstrwrapb(&prefix, (char *)buf, 12, 12);
    pstrwrapb(&suffix, (char *)buf + end - 5, 5, 5);
    return pstrhttp__casecmp(&prefix, "application/", 12)
        && pstrhttp__casecmp(&suffix, "+json", 5);
}

/* Appends `text` as the inside of a JSON string: quotes, backslashes and
   control characters escaped, the rest as is. Returns 0, or an error
   with `out` unchanged (ENOMEM, or EILSEQ if `text` isn't UTF-8). */
static int escape(pstring_t *out, const pstring_t *text) {
    static const char hex[] = "0123456789abcdef";
    const char *buf = pstrbuf(text);
    size_t length = pstrlen(out);
    int rc = 0;

    if (pstrisutf8(text) != PSTRING_TRUE)
        return EILSEQ;

    for (size_t i = 0; i < pstrlen(text) && !rc; i++) {
        unsigned char c = (unsigned char)buf[i];

        if (c == '"' || c == '\\') {
            char pair[2] = { '\\', (char)c };
            rc = pstrcatb(out, pair, 2);
        } else if (c < 0x20) {
            char u[6] = { '\\', 'u', '0', '0', hex[c >> 4], hex[c & 15] };
            rc = pstrcatb(out, u, 6);
        } else {
            rc = pstrcatc(out, (char)c);
        }
    }

    if (rc) {
        pstrcut(out, 0, length);
        return ENOMEM;
    }
    return 0;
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

    body = pstrhttp_res_body(ctx);
    pstrcut(body, 0, 0);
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

    body = pstrhttp_res_body(ctx);
    pstrcut(body, 0, 0);
    rc = pstrfmt(body, "{\"status\":%d,\"message\":\"", status);
    if (!rc && escape(body, &text))
        rc = pstrcats(body, reason, 0); /* Not UTF-8: the reason instead */
    if (!rc)
        rc = pstrcats(body, "\"}", 2);
    if (!rc)
        rc = pstrhttp_set_header(ctx, "Content-Type", "application/json");
    if (rc)
        return PSTRHTTP_NEXT; /* Leave it to the default rendering */

    pstrhttp_status(ctx, status);
    return PSTRHTTP_END;
}
