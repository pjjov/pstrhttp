/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI parsing, see fcgi.h. */

#include "proto/fcgi.h"
#include "proto/syntax.h"

#include <pstring/encoding.h>
#include <pstring/transform.h>
#include <string.h>

void pstrhttp__fcgi_header(char *out, int type, unsigned id, size_t length) {
    out[0] = 1;
    out[1] = (char)type;
    out[2] = (char)(id >> 8);
    out[3] = (char)id;
    out[4] = (char)(length >> 8);
    out[5] = (char)length;
    out[6] = out[7] = 0;
}

/* ------------------------------------------------------------------------ */
/* Records                                                                  */
/* ------------------------------------------------------------------------ */

static bool is_stream(int type) {
    return type == PSTRHTTP__FCGI_PARAMS || type == PSTRHTTP__FCGI_STDIN
        || type == PSTRHTTP__FCGI_DATA;
}

int pstrhttp__fcgi_next(
    struct pstrhttp__fcgi_reader *r,
    const char *in,
    size_t inLength,
    size_t *used,
    const char **data,
    size_t *length
) {
    const unsigned char *h;
    size_t content, n;

    *used = 0;
    *data = in;
    *length = 0;

    if (!r->left) {
        /* Between records: the padding of the last one, then a header. */
        n = r->padding < inLength ? r->padding : inLength;
        r->padding -= n;
        *used = n;
        if (inLength - n < PSTRHTTP__FCGI_HEADER)
            return PSTRHTTP__FCGI_MORE;

        h = (const unsigned char *)in + n;
        if (h[0] != 1)
            return PSTRHTTP__FCGI_BROKEN;
        content = (size_t)h[4] << 8 | h[5];
        if (!is_stream(h[1])) {
            if (content > PSTRHTTP__FCGI_CONTROL_MAX)
                return PSTRHTTP__FCGI_BROKEN;
            if (inLength - n - PSTRHTTP__FCGI_HEADER < content)
                return PSTRHTTP__FCGI_MORE;
        }

        *used += PSTRHTTP__FCGI_HEADER;
        r->type = h[1];
        r->id = (unsigned)h[2] << 8 | h[3];
        r->left = content;
        r->padding = h[6];
        if (!content)
            return PSTRHTTP__FCGI_RECORD;
    }

    n = inLength - *used;
    if (n > r->left)
        n = r->left;
    if (!n)
        return PSTRHTTP__FCGI_MORE;
    *data = in + *used;
    *length = n;
    *used += n;
    r->left -= n;
    return PSTRHTTP__FCGI_RECORD;
}

/* ------------------------------------------------------------------------ */
/* Variables                                                                */
/* ------------------------------------------------------------------------ */

/* One byte below 128, or four with the top bit set. */
static bool pair_length(const unsigned char **in, size_t *left, size_t *out) {
    const unsigned char *p = *in;

    if (*left && p[0] < 0x80) {
        *out = p[0];
        *in += 1;
        *left -= 1;
        return true;
    }
    if (*left < 4)
        return false;
    *out = (size_t)(p[0] & 0x7F) << 24 | (size_t)p[1] << 16 | (size_t)p[2] << 8
        | p[3];
    *in += 4;
    *left -= 4;
    return true;
}

bool pstrhttp__fcgi_pair(
    const char **in, size_t *length, pstring_t *name, pstring_t *value
) {
    const unsigned char *p = (const unsigned char *)*in;
    size_t left = *length, n, v;

    if (!pair_length(&p, &left, &n) || !pair_length(&p, &left, &v) || n > left
        || v > left - n)
        return false;

    *name = pstrhttp__slice((const char *)p, n);
    *value = pstrhttp__slice((const char *)p + n, v);
    *in = (const char *)p + n + v;
    *length = left - n - v;
    return true;
}

size_t pstrhttp__fcgi_put(char *out, const char *name, const char *value) {
    size_t n = strlen(name), v = strlen(value);

    out[0] = (char)n;
    out[1] = (char)v;
    memcpy(out + 2, name, n);
    memcpy(out + 2 + n, value, v);
    return 2 + n + v;
}

static bool is(const pstring_t *s, const char *text) {
    size_t n = strlen(text);
    return pstrlen(s) == n && memcmp(pstrbuf(s), text, n) == 0;
}

static int add_header(
    struct pstrhttp__fcgi_request *req, pstring_t name, const pstring_t *value
) {
    if (!pstrhttp__is_value(pstrbuf(value), pstrlen(value)))
        return 400;
    if (req->count == PSTRHTTP__FCGI_HEADERS_MAX)
        return 431;
    req->names[req->count] = name;
    req->values[req->count++] = *value;
    return 0;
}

/* `HTTP_ACCEPT_LANGUAGE` is `Accept-Language`: servers replace what can't
   be in a variable name with `_`, so an underscore can't be told apart. */
static int add_http(
    struct pstrhttp__fcgi_request *req,
    const pstring_t *name,
    const pstring_t *value,
    char **text
) {
    const char *in = pstrbuf(name) + 5;
    size_t n = pstrlen(name) - 5;
    char *out = *text;
    bool first = true;
    pstring_t h;

    if (!n)
        return 400;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];

        if (!pstrhttp__is_tchar(c))
            return 400;
        if (c == '_')
            c = '-';
        else if (!first && c >= 'A' && c <= 'Z')
            c += 32;
        else if (first && c >= 'a' && c <= 'z')
            c -= 32;
        first = c == '-';
        out[i] = c;
    }
    *text += n;

    h = pstrhttp__slice(out, n);
    /* CONTENT_TYPE and CONTENT_LENGTH say the same. */
    if (is(&h, "Content-Type") || is(&h, "Content-Length"))
        return 0;
    if (is(&h, "Transfer-Encoding")) {
        /* Between client and web server, which took it off. Without a
           length it still says that there is a body. */
        req->unsized = true;
        return 0;
    }
    return add_header(req, h, value);
}

/** Variables that become headers or parts of the target. */
struct cgi {
    pstring_t type, size, script, path, query;
};

/* Stores a variable that isn't a header; others are ignored. */
static void set_variable(
    struct pstrhttp__fcgi_request *req,
    struct cgi *cgi,
    const pstring_t *name,
    const pstring_t *value
) {
    if (is(name, "REQUEST_METHOD"))
        req->method = *value;
    else if (is(name, "REQUEST_URI"))
        req->target = *value;
    else if (is(name, "CONTENT_TYPE"))
        cgi->type = *value;
    else if (is(name, "CONTENT_LENGTH"))
        cgi->size = *value;
    else if (is(name, "REMOTE_ADDR"))
        req->remoteAddr = *value;
    else if (is(name, "HTTPS"))
        req->secure |= pstrlen(value) && !is(value, "off");
    else if (is(name, "REQUEST_SCHEME"))
        req->secure |= is(value, "https");
    else if (is(name, "SCRIPT_NAME"))
        cgi->script = *value;
    else if (is(name, "PATH_INFO"))
        cgi->path = *value;
    else if (is(name, "QUERY_STRING"))
        cgi->query = *value;
}

/* Adds the headers that describe the body. Returns 0 or a status. */
static int body_headers(
    struct pstrhttp__fcgi_request *req, const struct cgi *cgi
) {
    pstring_t chunked = pstrhttp__slice("chunked", 7);
    const pstring_t *size = &cgi->size;
    int rc = 0;

    if (pstrlen(&cgi->type))
        rc = add_header(req, pstrhttp__slice("Content-Type", 12), &cgi->type);
    if (rc)
        return rc;

    /* Empty means there is none. */
    if (pstrlen(size)) {
        if (!pstrhttp__number(pstrbuf(size), pstrlen(size), &req->length))
            return 400;
        req->hasLength = true;
        req->unsized = false;
        return add_header(req, pstrhttp__slice("Content-Length", 14), size);
    }
    if (req->unsized)
        return add_header(
            req, pstrhttp__slice("Transfer-Encoding", 17), &chunked
        );
    return 0;
}

/* Rebuilds the target in `text` from the decoded parts. */
static pstring_t build_target(const struct cgi *cgi, char *text) {
    size_t query = pstrlen(&cgi->query);
    pstring_t out;

    /* Escaping at most triples the paths, so nothing here can fail. */
    pstrwrapb(
        &out,
        text,
        0,
        3 * (pstrlen(&cgi->script) + pstrlen(&cgi->path)) + query + 2
    );
    pstrenc_url_safe(&out, &cgi->script, PSTRHTTP__PATH_SAFE);
    pstrenc_url_safe(&out, &cgi->path, PSTRHTTP__PATH_SAFE);
    if (!pstrlen(&out))
        pstrcatc(&out, '/');
    if (query) {
        pstrcatc(&out, '?');
        pstrcat(&out, &cgi->query);
    }
    return pstrhttp__slice(text, pstrlen(&out));
}

int pstrhttp__fcgi_parse(
    struct pstrhttp__fcgi_request *req,
    const char *params,
    size_t length,
    char *text
) {
    const pstring_t none = pstrhttp__slice("", 0);
    struct cgi cgi = { none, none, none, none, none };
    int rc;

    req->count = 0;
    req->secure = req->unsized = req->hasLength = false;
    req->length = 0;
    req->method = req->target = req->remoteAddr = none;

    /* If a server sends a variable twice, the last one counts. */
    while (length) {
        pstring_t name, value;

        if (!pstrhttp__fcgi_pair(&params, &length, &name, &value))
            return 400;
        if (pstrlen(&name) < 5 || memcmp(pstrbuf(&name), "HTTP_", 5) != 0)
            set_variable(req, &cgi, &name, &value);
        else if ((rc = add_http(req, &name, &value, &text)))
            return rc;
    }

    if (!pstrhttp__is_token(pstrbuf(&req->method), pstrlen(&req->method)))
        return 400;
    if ((rc = body_headers(req, &cgi)))
        return rc;

    /* Not part of CGI, but every server has it: the target as sent. */
    if (!pstrlen(&req->target))
        req->target = build_target(&cgi, text);
    return pstrhttp__is_value(pstrbuf(&req->target), pstrlen(&req->target))
        ? 0
        : 400;
}
