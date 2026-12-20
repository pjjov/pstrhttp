/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTTP/1.1 parsing, see h1.h. */

#include "h1.h"
#include "syntax.h"

#include <string.h>

/* ------------------------------------------------------------------------ */
/* Finding the end of the head                                              */
/* ------------------------------------------------------------------------ */

void pstrhttp__h1_scan_init(struct pstrhttp__h1_scan *s, size_t max) {
    memset(s, 0, sizeof(*s));
    s->max = max;
}

int pstrhttp__h1_scan(
    struct pstrhttp__h1_scan *s, const char *buf, size_t length
) {
    while (s->pos < length) {
        char c = buf[s->pos];

        if (s->pos >= s->max)
            return s->lines ? 431 : 414;

        if (s->cr) {
            bool empty = s->line + 1 == s->pos;

            if (c != '\n')
                return 400;
            s->cr = false;
            s->pos++;
            s->line = s->pos;
            if (!empty)
                s->lines++;
            else if (s->lines)
                return PSTRHTTP__H1_DONE;
            else
                s->start = s->pos; /* Empty lines before a request */
            continue;
        }

        if (c == '\r')
            s->cr = true;
        else if (!pstrhttp__is_text(c))
            return 400;
        s->pos++;
    }
    return PSTRHTTP__H1_MORE;
}

/* ------------------------------------------------------------------------ */
/* Request line                                                             */
/* ------------------------------------------------------------------------ */

/* Checks `host[:port]`. Not a full grammar: only characters that can
   appear in one, and a numeric port. */
static bool host_valid(const char *s, size_t length) {
    size_t i = 0;

    if (length && s[0] == '[') {
        for (i = 1; i < length && s[i] != ']'; i++) {
            if (!pf_isalnum(s[i]) && !strchr(":.-_~%", s[i]))
                return false;
        }
        if (i++ == length)
            return false;
    } else {
        for (; i < length && s[i] != ':'; i++) {
            if (!pf_isalnum(s[i]) && !strchr("-._~%!$&'()*+,;=", s[i]))
                return false;
        }
    }

    if (i == length)
        return true;
    if (s[i++] != ':')
        return false;
    for (; i < length; i++) {
        if (!pf_isdigit(s[i]))
            return false;
    }
    return true;
}

/* Turns `http://host/path` into `/path`, with `host` in `*authority`. */
static int absolute_form(
    struct pstrhttp__h1_request *req,
    char *s,
    size_t length,
    pstring_t *authority
) {
    size_t scheme, host;
    char *a;

    if (length >= 7 && pstrhttp__same(s, 7, "http://"))
        scheme = 7;
    else if (length >= 8 && pstrhttp__same(s, 8, "https://"))
        scheme = 8;
    else
        return 400;

    a = s + scheme;
    length -= scheme;
    for (host = 0; host < length && a[host] != '/' && a[host] != '?'; host++)
        ;
    if (!host || !host_valid(a, host))
        return 400;

    if (host == length || a[host] == '?') {
        /* No path: move the host over a slash of `://`, which leaves
           room to write one after it. */
        a = memmove(a - 1, a, host);
        a[host] = '/';
        length++;
    }
    *authority = pstrhttp__slice(a, host);
    req->target = pstrhttp__slice(a + host, length - host);
    return PSTRHTTP__H1_DONE;
}

/* `method SP target SP HTTP/1.x`, with exactly one space each. */
static int request_line(
    struct pstrhttp__h1_request *req,
    char *line,
    size_t length,
    pstring_t *authority
) {
    size_t i = 0, start;
    const char *v;

    while (i < length && pstrhttp__is_tchar(line[i]))
        i++;
    if (!i || i == length || line[i] != ' ')
        return 400;
    req->method = pstrhttp__slice(line, i);

    start = ++i;
    while (i < length && line[i] > 0x20 && line[i] < 0x7F && line[i] != '#')
        i++;
    if (i == start || i == length || line[i] != ' ')
        return 400;

    v = line + i + 1;
    if (length - i - 1 != 8 || memcmp(v, "HTTP/", 5) != 0 || !pf_isdigit(v[5])
        || v[6] != '.' || !pf_isdigit(v[7]))
        return 400;
    if (v[5] != '1')
        return 505;
    req->minor = v[7] != '0';

    /* `*` (OPTIONS) and `host:port` (CONNECT) go on as they are: the
       core has no route for them. */
    if (line[start] == '/' || (i - start == 1 && line[start] == '*')
        || pstrhttp__same(line, start - 1, "connect")) {
        req->target = pstrhttp__slice(line + start, i - start);
        return PSTRHTTP__H1_DONE;
    }
    return absolute_form(req, line + start, i - start, authority);
}

/* ------------------------------------------------------------------------ */
/* Header fields                                                            */
/* ------------------------------------------------------------------------ */

/* Reads the `close` and `keep-alive` options of a `Connection` field. */
static void connection_options(
    const char *s, size_t length, bool *closes, bool *keeps
) {
    const char *end = s + length;
    pstring_t option;

    while (pstrhttp__next_item(&s, end, &option)) {
        if (pstrhttp__casecmp(&option, "close", 5))
            *closes = true;
        else if (pstrhttp__casecmp(&option, "keep-alive", 10))
            *keeps = true;
    }
}

int pstrhttp__h1_parse(
    struct pstrhttp__h1_request *req, char *head, size_t length
) {
    pstring_t authority;
    char *line = head, *end = head + length;
    size_t host = 0, hosts = 0;
    bool first = true, closes = false, keeps = false, absolute = false;

    req->count = 0;
    req->minor = 0;
    req->expect = req->chunked = req->hasLength = false;
    req->length = 0;
    authority = pstrhttp__slice(head, 0);

    for (;;) {
        char *cr = memchr(line, '\r', (size_t)(end - line));
        size_t n, nameLength, start, stop;
        char *value;

        /* The scan found well-formed lines; don't rely on it. */
        if (!cr || cr + 1 == end || cr[1] != '\n')
            return 400;
        n = (size_t)(cr - line);

        if (first) {
            int rc = request_line(req, line, n, &authority);

            if (rc)
                return rc;
            absolute = pstrlen(&authority) > 0;
            first = false;
            line = cr + 2;
            continue;
        }
        if (!n) {
            if (cr + 2 != end)
                return 400;
            break;
        }

        /* A name right before the colon: this refuses folded lines,
           which start with whitespace, too. */
        for (nameLength = 0; nameLength < n; nameLength++) {
            if (!pstrhttp__is_tchar(line[nameLength]))
                break;
        }
        if (!nameLength || nameLength == n || line[nameLength] != ':')
            return 400;

        start = nameLength + 1;
        stop = n;
        while (start < stop && pstrhttp__is_space(line[start]))
            start++;
        while (stop > start && pstrhttp__is_space(line[stop - 1]))
            stop--;
        for (size_t i = start; i < stop; i++) {
            if (!pstrhttp__is_text(line[i]))
                return 400;
        }
        value = line + start;
        n = stop - start;

        if (pstrhttp__same(line, nameLength, "host")) {
            if (hosts++ || !host_valid(value, n))
                return 400;
            host = req->count;
        } else if (pstrhttp__same(line, nameLength, "content-length")) {
            uint64_t v;

            if (!pstrhttp__number(value, n, &v)
                || (req->hasLength && v != req->length))
                return 400;
            req->hasLength = true;
            req->length = v;
        } else if (pstrhttp__same(line, nameLength, "transfer-encoding")) {
            /* HTTP/1.0 has no codings: whoever sent this may see the
               end of the request elsewhere. */
            if (req->chunked || !req->minor)
                return 400;
            if (!pstrhttp__same(value, n, "chunked"))
                return 501;
            req->chunked = true;
        } else if (pstrhttp__same(line, nameLength, "connection")) {
            connection_options(value, n, &closes, &keeps);
        } else if (pstrhttp__same(line, nameLength, "expect") && req->minor) {
            if (!pstrhttp__same(value, n, "100-continue"))
                return 417;
            req->expect = true;
        }

        if (req->minor || !pstrhttp__same(line, nameLength, "upgrade")) {
            if (req->count == PSTRHTTP__H1_HEADERS_MAX)
                return 431;
            req->names[req->count] = pstrhttp__slice(line, nameLength);
            req->values[req->count] = pstrhttp__slice(value, n);
            req->count++;
        }
        line = cr + 2;
    }

    if ((req->minor && !hosts) || (req->chunked && req->hasLength))
        return 400;
    if (absolute && hosts)
        req->values[host] = authority;

    req->keepAlive = !closes && (req->minor || keeps);
    return PSTRHTTP__H1_DONE;
}

/* ------------------------------------------------------------------------ */
/* Chunked bodies                                                           */
/* ------------------------------------------------------------------------ */

enum {
    SIZE, /* Zero: the start */
    EXTENSION_SPACE,
    EXTENSION,
    SIZE_LF,
    DATA,
    DATA_CR,
    DATA_LF,
    TRAILER, /* Start of a trailer line, or of the last one */
    TRAILER_NAME,
    TRAILER_VALUE,
    TRAILER_LF,
    LAST_LF,
    FINISHED,
};

/* Handles one byte outside of chunk data. Returns false if it can't be
   there. */
static bool chunked_byte(struct pstrhttp__h1_chunked *d, char c) {
    switch (d->state) {
    case SIZE: {
        int digit = pf_digit_value(c, 16);

        if (digit >= 0) {
            if (d->digits++ == 16)
                return false;
            d->left = d->left << 4 | (unsigned)digit;
            return true;
        }
        if (!d->digits)
            return false;
        d->digits = 0;
        d->extra = 0;
        d->state = EXTENSION_SPACE;
    }
        /* fall through */

    case EXTENSION_SPACE:
        /* Some clients pad the size with spaces. */
        if (c == '\r') {
            d->state = SIZE_LF;
            return true;
        }
        if (c == ';')
            d->state = EXTENSION;
        else if (!pstrhttp__is_space(c))
            return false;
        return ++d->extra <= PSTRHTTP__H1_EXTENSION_MAX;

    case EXTENSION:
        if (c == '\r') {
            d->state = SIZE_LF;
            return true;
        }
        return pstrhttp__is_text(c) && ++d->extra <= PSTRHTTP__H1_EXTENSION_MAX;

    case SIZE_LF:
        d->state = d->left ? DATA : TRAILER;
        d->extra = 0;
        return c == '\n';

    case DATA_CR:
        d->state = DATA_LF;
        return c == '\r';

    case DATA_LF:
        d->state = SIZE;
        return c == '\n';

    case TRAILER:
        if (c == '\r') {
            d->state = LAST_LF;
            return true;
        }
        d->state = TRAILER_NAME;
        return pstrhttp__is_tchar(c) && ++d->extra <= PSTRHTTP__H1_TRAILERS_MAX;

    case TRAILER_NAME:
        if (c == ':')
            d->state = TRAILER_VALUE;
        else if (!pstrhttp__is_tchar(c))
            return false;
        return ++d->extra <= PSTRHTTP__H1_TRAILERS_MAX;

    case TRAILER_VALUE:
        if (c == '\r') {
            d->state = TRAILER_LF;
            return true;
        }
        return pstrhttp__is_text(c) && ++d->extra <= PSTRHTTP__H1_TRAILERS_MAX;

    case TRAILER_LF:
        d->state = TRAILER;
        return c == '\n';

    case LAST_LF:
        d->state = FINISHED;
        return c == '\n';

    default:
        return false;
    }
}

int pstrhttp__h1_chunked_next(
    struct pstrhttp__h1_chunked *d,
    const char *in,
    size_t length,
    size_t *used,
    const char **data,
    size_t *dataLength
) {
    size_t i = 0;

    *data = in;
    *dataLength = 0;

    while (d->state != FINISHED && i < length) {
        if (d->state == DATA) {
            size_t n = length - i;

            if (n > d->left)
                n = (size_t)d->left;
            d->left -= n;
            if (!d->left)
                d->state = DATA_CR;
            *data = in + i;
            *dataLength = n;
            *used = i + n;
            return PSTRHTTP__H1_MORE;
        }
        if (!chunked_byte(d, in[i++])) {
            *used = i;
            return 400;
        }
    }

    *used = i;
    return d->state == FINISHED ? PSTRHTTP__H1_DONE : PSTRHTTP__H1_MORE;
}
