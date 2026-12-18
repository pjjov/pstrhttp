/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  FastCGI parsing, see fcgi.h. */

#include "fcgi.h"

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

    pstrwrapb(name, (char *)p, n, n);
    pstrwrapb(value, (char *)p + n, v, v);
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

static bool is_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9');
}

static bool is_token(char c) {
    return is_alnum(c) || (c && strchr("!#$%&'*+-.^_`|~", c));
}

static bool valid_value(const pstring_t *s) {
    for (size_t i = 0; i < pstrlen(s); i++) {
        unsigned char c = (unsigned char)pstrbuf(s)[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F)
            return false;
    }
    return true;
}

static int add_header(
    struct pstrhttp__fcgi_request *req, pstring_t name, const pstring_t *value
) {
    if (!valid_value(value))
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

        if (!is_token(c))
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

    pstrwrapb(&h, out, n, n);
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

static bool parse_length(const pstring_t *s, uint64_t *out) {
    uint64_t n = 0;

    for (size_t i = 0; i < pstrlen(s); i++) {
        char c = pstrbuf(s)[i];
        if (c < '0' || c > '9' || n > (UINT64_MAX - 9) / 10)
            return false;
        n = n * 10 + (uint64_t)(c - '0');
    }
    *out = n;
    return true;
}

/* Escapes a decoded path again. */
static char *put_path(char *out, const pstring_t *path) {
    static const char digits[] = "0123456789ABCDEF";

    for (size_t i = 0; i < pstrlen(path); i++) {
        unsigned char c = (unsigned char)pstrbuf(path)[i];

        if (is_alnum((char)c) || (c && strchr("/-._~!$&'()*+,;=:@", c))) {
            *out++ = (char)c;
        } else {
            *out++ = '%';
            *out++ = digits[c >> 4];
            *out++ = digits[c & 15];
        }
    }
    return out;
}

int pstrhttp__fcgi_parse(
    struct pstrhttp__fcgi_request *req,
    const char *params,
    size_t length,
    char *text
) {
    pstring_t name, value, type, size, script, path, query;
    int rc;

    req->count = 0;
    req->secure = req->unsized = req->hasLength = false;
    req->length = 0;
    pstrwrapb(&req->method, "", 0, 0);
    req->target = req->remoteAddr = req->method;
    type = size = script = path = query = req->method;

    /* If a server sends a variable twice, the last one counts. */
    while (length) {
        if (!pstrhttp__fcgi_pair(&params, &length, &name, &value))
            return 400;

        if (pstrlen(&name) >= 5 && memcmp(pstrbuf(&name), "HTTP_", 5) == 0) {
            rc = add_http(req, &name, &value, &text);
            if (rc)
                return rc;
        } else if (is(&name, "REQUEST_METHOD")) {
            req->method = value;
        } else if (is(&name, "REQUEST_URI")) {
            req->target = value;
        } else if (is(&name, "CONTENT_TYPE")) {
            type = value;
        } else if (is(&name, "CONTENT_LENGTH")) {
            size = value;
        } else if (is(&name, "REMOTE_ADDR")) {
            req->remoteAddr = value;
        } else if (is(&name, "HTTPS")) {
            req->secure |= pstrlen(&value) && !is(&value, "off");
        } else if (is(&name, "REQUEST_SCHEME")) {
            req->secure |= is(&value, "https");
        } else if (is(&name, "SCRIPT_NAME")) {
            script = value;
        } else if (is(&name, "PATH_INFO")) {
            path = value;
        } else if (is(&name, "QUERY_STRING")) {
            query = value;
        }
    }

    if (!pstrlen(&req->method))
        return 400;
    for (size_t i = 0; i < pstrlen(&req->method); i++) {
        if (!is_token(pstrbuf(&req->method)[i]))
            return 400;
    }

    if (pstrlen(&type)) {
        pstrwrap(&name, "Content-Type", 0, 0);
        rc = add_header(req, name, &type);
        if (rc)
            return rc;
    }
    /* Empty means there is none. */
    if (pstrlen(&size)) {
        if (!parse_length(&size, &req->length))
            return 400;
        req->hasLength = true;
        req->unsized = false;
        pstrwrap(&name, "Content-Length", 0, 0);
        rc = add_header(req, name, &size);
        if (rc)
            return rc;
    } else if (req->unsized) {
        pstrwrap(&name, "Transfer-Encoding", 0, 0);
        pstrwrap(&value, "chunked", 0, 0);
        rc = add_header(req, name, &value);
        if (rc)
            return rc;
    }

    /* Not part of CGI, but every server has it: the target as sent. */
    if (!pstrlen(&req->target)) {
        char *out = put_path(put_path(text, &script), &path);

        if (out == text)
            *out++ = '/';
        if (pstrlen(&query)) {
            *out++ = '?';
            memcpy(out, pstrbuf(&query), pstrlen(&query));
            out += pstrlen(&query);
        }
        pstrwrapb(
            &req->target, text, (size_t)(out - text), (size_t)(out - text)
        );
    }
    return valid_value(&req->target) ? 0 : 400;
}
