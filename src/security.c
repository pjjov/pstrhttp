/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Security middleware: constant-time comparison and security headers.

    Built-in hooks keep their settings in the hook data (`ctx->hookData`),
    copied into the server arena when the hook is added.
*/

#include "internal.h"

#include <errno.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Comparison                                                               */
/* ------------------------------------------------------------------------ */

PSTR_API int pstrhttp_secure_equal(const pstring_t *a, const pstring_t *b) {
    const volatile unsigned char *x, *y;
    size_t la, lb;
    unsigned diff;

    if (!a || !b)
        return 0;

    x = (const volatile unsigned char *)pstrbuf(a);
    y = (const volatile unsigned char *)pstrbuf(b);
    la = pstrlen(a);
    lb = pstrlen(b);

    /* Walks all of `a` whatever `b` holds, so the time only depends on
       the lengths. Past the end of `b`, `a` is compared with itself. */
    diff = la != lb;
    for (size_t i = 0; i < la; i++) {
        unsigned char c = i < lb ? y[i] : x[i];
        diff |= x[i] ^ c;
    }
    return diff == 0;
}

/* ------------------------------------------------------------------------ */
/* Security headers                                                         */
/* ------------------------------------------------------------------------ */

static bool has_header(pstrhttp_ctx_t *ctx, const char *name) {
    size_t length = strlen(name);

    VECFOREACH(ctx->resHeaders, h) {
        if (pstrhttp__casecmp(&h->name, name, length))
            return true;
    }
    return false;
}

/* Adds a header unless the response already has one of that name, so
   handlers can override the defaults. */
static int set_default(
    pstrhttp_ctx_t *ctx, const char *name, const char *value
) {
    if (has_header(ctx, name))
        return 0;
    return pstrhttp__add_header(ctx, name, strlen(name), value, strlen(value));
}

/* AFTER hook; the hook data is the CSP or NULL. */
static int security_headers(pstrhttp_ctx_t *ctx) {
    const char *csp = ctx->hookData;

    if (set_default(ctx, "X-Content-Type-Options", "nosniff")
        || set_default(
            ctx, "Referrer-Policy", "strict-origin-when-cross-origin"
        )
        || set_default(ctx, "X-Frame-Options", "SAMEORIGIN")
        || (pstrhttp_is_secure(ctx)
            && set_default(
                ctx, "Strict-Transport-Security", "max-age=31536000"
            ))
        || (csp && set_default(ctx, "Content-Security-Policy", csp)))
        return -ENOMEM;
    return PSTRHTTP_NEXT;
}

PSTR_API int pstrhttp_use_security_headers(
    pstrhttp_node_t *node, const char *csp
) {
    static const char call[] = "pstrhttp_use_security_headers";
    pstrhttp_t *srv = pstrhttp__usable(node, call);
    pstring_t copy = { 0 };

    if (!srv)
        return pstrhttp__sticky(node);

    if (csp) {
        size_t length = strlen(csp);

        if (pstrhttp__check_value(csp, length))
            return pstrhttp__fail_at(node, EINVAL, call, "invalid CSP");
        if (pstrhttp__strdup(srv, &copy, csp, length))
            return pstrhttp__fail_at(node, ENOMEM, call, "out of memory");
    }

    return pstrhttp__use(
        node,
        PSTRHTTP_PHASE_AFTER,
        security_headers,
        csp ? (void *)pstrbuf(&copy) : NULL,
        call
    );
}
