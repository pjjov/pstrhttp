/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  HTTP/1.1 parsing, see h1.h. */

#include "proto/h1.h"
#include "proto/syntax.h"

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

/** What the header fields said besides the request. */
struct fields {
    size_t host, hosts; /** Index of the `Host` field, and how many */
    bool closes, keeps; /** `Connection` options */
};

/* Splits `name: value` and checks the characters of both. */
static bool split_field(
    const char *line, size_t length, pstring_t *name, pstring_t *value
) {
    const char *start, *stop = line + length;
    size_t n = 0;

    /* The colon comes right after the name: this refuses folded lines,
       which start with whitespace, too. */
    while (n < length && pstrhttp__is_tchar(line[n]))
        n++;
    if (!n || n == length || line[n] != ':')
        return false;

    start = line + n + 1;
    pstrhttp__trim(&start, &stop);
    *name = pstrhttp__slice(line, n);
    *value = pstrhttp__slice(start, (size_t)(stop - start));
    return pstrhttp__is_value(start, (size_t)(stop - start));
}

/* Handles the fields that frame the request or steer the connection.
   Returns 0 or a status. */
static int special_field(
    struct pstrhttp__h1_request *req,
    struct fields *f,
    const pstring_t *name,
    const pstring_t *value
) {
    const char *v = pstrbuf(value);
    size_t n = pstrlen(value);

    if (pstrhttp__casecmp(name, "host", 4)) {
        if (f->hosts++ || !host_valid(v, n))
            return 400;
        f->host = req->count;
    } else if (pstrhttp__casecmp(name, "content-length", 14)) {
        uint64_t length;

        if (!pstrhttp__number(v, n, &length)
            || (req->hasLength && length != req->length))
            return 400;
        req->hasLength = true;
        req->length = length;
    } else if (pstrhttp__casecmp(name, "transfer-encoding", 17)) {
        /* HTTP/1.0 has no codings: whoever sent this may see the end of
           the request elsewhere. */
        if (req->chunked || !req->minor)
            return 400;
        if (!pstrhttp__same(v, n, "chunked"))
            return 501;
        req->chunked = true;
    } else if (pstrhttp__casecmp(name, "connection", 10)) {
        connection_options(v, n, &f->closes, &f->keeps);
    } else if (pstrhttp__casecmp(name, "expect", 6) && req->minor) {
        if (!pstrhttp__same(v, n, "100-continue"))
            return 417;
        req->expect = true;
    }
    return 0;
}

/* Returns the length of the line at `line`, without its CRLF, or -1. The
   scan found well-formed lines; this doesn't rely on it. */
static ptrdiff_t line_length(const char *line, const char *end) {
    const char *cr = memchr(line, '\r', (size_t)(end - line));
    return cr && cr + 1 < end && cr[1] == '\n' ? cr - line : -1;
}

int pstrhttp__h1_parse(
    struct pstrhttp__h1_request *req, char *head, size_t length
) {
    pstring_t authority = pstrhttp__slice(head, 0);
    char *line = head, *end = head + length;
    struct fields f = { 0 };
    ptrdiff_t n;
    int rc;

    req->count = 0;
    req->minor = 0;
    req->expect = req->chunked = req->hasLength = false;
    req->length = 0;

    if ((n = line_length(line, end)) < 0)
        return 400;
    if ((rc = request_line(req, line, (size_t)n, &authority)))
        return rc;

    while ((n = line_length(line += n + 2, end)) > 0) {
        pstring_t name, value;

        if (!split_field(line, (size_t)n, &name, &value))
            return 400;
        if ((rc = special_field(req, &f, &name, &value)))
            return rc;

        /* HTTP/1.0 has no upgrades. */
        if (!req->minor && pstrhttp__casecmp(&name, "upgrade", 7))
            continue;
        if (req->count == PSTRHTTP__H1_HEADERS_MAX)
            return 431;
        req->names[req->count] = name;
        req->values[req->count] = value;
        req->count++;
    }

    /* The empty line must be the last one. */
    if (n < 0 || line + 2 != end)
        return 400;
    if ((req->minor && !f.hosts) || (req->chunked && req->hasLength))
        return 400;
    if (pstrlen(&authority) && f.hosts)
        req->values[f.host] = authority;

    req->keepAlive = !f.closes && (req->minor || f.keeps);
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
