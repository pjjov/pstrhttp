/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Streaming `multipart/form-data` parser, see multipart.h.

    The delimiter `\r\n--boundary` is found with KMP, one byte at a time
    and across chunks: `matched` bytes of it are held back, and when a
    match fails they are emitted from `delim` itself (they are equal to
    its prefix), so no body byte is ever copied. The preamble starts with
    two matched bytes, as if a CRLF preceded the input, so a body may
    begin with the first boundary.
*/

#include "multipart.h"

#include <cpolyfill/errno.h>
#include <errno.h>
#include <string.h>

enum {
    MP_PREAMBLE,
    MP_AFTER,   /** Right after a delimiter: `--`, padding or CRLF */
    MP_DASH,    /** After `-`: the closing delimiter */
    MP_PADDING, /** Transport padding before the CRLF */
    MP_CR,      /** CR seen, LF expected */
    MP_HEADERS,
    MP_HEADER_CR,
    MP_BODY,
    MP_EPILOGUE,
};

/* ------------------------------------------------------------------------ */
/* Tokens and parameters                                                    */
/* ------------------------------------------------------------------------ */

static bool is_tchar(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || (c && strchr("!#$%&'*+-.^_`|~", c));
}

static bool is_ows(char c) { return c == ' ' || c == '\t'; }

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static bool ieq(const char *a, size_t length, const char *b) {
    if (strlen(b) != length)
        return false;
    for (size_t i = 0; i < length; i++) {
        if (lower(a[i]) != b[i])
            return false;
    }
    return true;
}

static void skip_ows(const char **in, size_t *left) {
    while (*left && is_ows(**in))
        ++*in, --*left;
}

/* Reads a token; returns its length, 0 if there is none. */
static size_t token(const char **in, size_t *left) {
    size_t n = 0;

    while (n < *left && is_tchar((unsigned char)(*in)[n]))
        n++;
    *in += n;
    *left -= n;
    return n;
}

int pstrhttp__mp_param(
    const char **in,
    size_t *left,
    const char **name,
    size_t *nameLength,
    const char **value,
    size_t *valueLength,
    bool *quoted
) {
    skip_ows(in, left);
    if (*left == 0)
        return 0;
    if (**in != ';')
        return -1;
    ++*in, --*left;
    skip_ows(in, left);
    if (*left == 0)
        return 0; /* A trailing `;` */

    *name = *in;
    *nameLength = token(in, left);
    if (*nameLength == 0 || *left == 0 || **in != '=')
        return -1;
    ++*in, --*left;

    *quoted = *left && **in == '"';
    if (!*quoted) {
        *value = *in;
        *valueLength = token(in, left);
        return *valueLength ? 1 : -1;
    }

    ++*in, --*left;
    *value = *in;
    for (size_t i = 0; i < *left; i++) {
        unsigned char c = (unsigned char)(*in)[i];

        if (c == '"') {
            *valueLength = i;
            *in += i + 1;
            *left -= i + 1;
            return 1;
        }
        if (c == '\\') {
            if (++i == *left)
                return -1;
            c = (unsigned char)(*in)[i];
        }
        /* qdtext and quoted-pair: no controls but HTAB. */
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return -1;
    }
    return -1; /* Unterminated */
}

/* Copies a parameter value into the allocator, NUL-terminated, without
   the backslashes of a quoted string. */
static int copy_value(
    struct pstrhttp__mp *mp,
    pstring_t *out,
    const char *value,
    size_t length,
    bool quoted
) {
    char *copy = allocate(mp->alloc, length + 1);
    size_t n = 0;

    if (!copy)
        return ENOMEM;

    for (size_t i = 0; i < length; i++) {
        if (quoted && value[i] == '\\')
            i++;
        copy[n++] = value[i];
    }
    copy[n] = '\0';
    return pstrwrapb(out, copy, n, n) ? ENOMEM : 0;
}

/* ------------------------------------------------------------------------ */
/* Setup                                                                    */
/* ------------------------------------------------------------------------ */

static bool valid_boundary(const char *b, size_t length) {
    if (length == 0 || length > PSTRHTTP__MP_BOUNDARY_MAX
        || b[length - 1] == ' ')
        return false;

    for (size_t i = 0; i < length; i++) {
        char c = b[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || strchr("'()+_,-./:=? ", c)))
            return false;
    }
    return true;
}

int pstrhttp__mp_init(
    struct pstrhttp__mp *mp,
    const char *contentType,
    size_t length,
    allocator_t *alloc,
    pstrhttp__mp_fn *fn,
    void *user
) {
    const char *in = contentType, *type, *name, *value, *boundary = NULL;
    size_t left = length, typeLength, nameLength, valueLength, blen = 0;
    bool quoted;
    int rc;

    memset(mp, 0, sizeof(*mp));
    mp->fn = fn;
    mp->user = user;
    mp->alloc = alloc;

    if (!in)
        return ENOTSUP;

    skip_ows(&in, &left);
    type = in;
    typeLength = token(&in, &left);
    if (!typeLength || !left || *in != '/')
        return ENOTSUP;
    in++, left--;
    typeLength += 1 + token(&in, &left);
    if (!ieq(type, typeLength, "multipart/form-data"))
        return ENOTSUP;

    while ((rc = pstrhttp__mp_param(
                &in, &left, &name, &nameLength, &value, &valueLength, &quoted
            ))
           > 0) {
        if (ieq(name, nameLength, "boundary")) {
            /* Boundary characters never need escaping. */
            if (boundary || (quoted && memchr(value, '\\', valueLength)))
                return EBADMSG;
            boundary = value;
            blen = valueLength;
        }
    }
    if (rc < 0 || !boundary || !valid_boundary(boundary, blen))
        return EBADMSG;

    memcpy(mp->delim, "\r\n--", 4);
    memcpy(mp->delim + 4, boundary, blen);
    mp->delimLength = blen + 4;

    /* KMP failure links: fail[m] is the longest proper prefix of
       delim[0..m) that is also its suffix. */
    mp->fail[0] = mp->fail[1] = 0;
    for (size_t m = 2, k = 0; m <= mp->delimLength; m++) {
        while (k && mp->delim[m - 1] != mp->delim[k])
            k = mp->fail[k];
        if (mp->delim[m - 1] == mp->delim[k])
            k++;
        mp->fail[m] = (unsigned char)k;
    }

    mp->state = MP_PREAMBLE;
    mp->matched = 2; /* The CRLF before the first boundary is optional */
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Part headers                                                             */
/* ------------------------------------------------------------------------ */

static int disposition(struct pstrhttp__mp *mp, const char *in, size_t left) {
    const char *type = in, *name, *value;
    size_t typeLength, nameLength, valueLength;
    bool quoted, hasName = false, hasFilename = false;
    int rc;

    if (mp->hasDisposition)
        return EBADMSG;
    mp->hasDisposition = true;

    typeLength = token(&in, &left);
    if (!ieq(type, typeLength, "form-data"))
        return EBADMSG;

    while ((rc = pstrhttp__mp_param(
                &in, &left, &name, &nameLength, &value, &valueLength, &quoted
            ))
           > 0) {
        pstring_t *out = NULL;
        bool *seen = NULL;

        if (ieq(name, nameLength, "name"))
            out = &mp->name, seen = &hasName;
        else if (ieq(name, nameLength, "filename"))
            out = &mp->filename, seen = &hasFilename;
        else
            continue; /* filename*, size, ...: not used */

        if (*seen)
            return EBADMSG;
        *seen = true;
        if (copy_value(mp, out, value, valueLength, quoted))
            return ENOMEM;
    }
    if (rc < 0 || !hasName)
        return EBADMSG;

    mp->part.filename = hasFilename ? &mp->filename : NULL;
    return 0;
}

/* Handles one header line, without its CRLF. */
static int header_line(struct pstrhttp__mp *mp) {
    const char *in = mp->line, *name, *end;
    size_t left = mp->lineLength, nameLength;

    if (left == 0) {
        /* End of the headers. */
        if (!mp->hasDisposition)
            return EBADMSG;
        mp->part.name = &mp->name;
        mp->state = MP_BODY;
        mp->matched = 0;
        return 0;
    }

    name = in;
    nameLength = token(&in, &left);
    if (nameLength == 0 || left == 0 || *in != ':')
        return EBADMSG; /* Also obsolete line folding */
    in++, left--;
    skip_ows(&in, &left);
    end = in + left;
    while (end > in && is_ows(end[-1]))
        end--;
    left = (size_t)(end - in);

    if (ieq(name, nameLength, "content-disposition"))
        return disposition(mp, in, left);

    if (ieq(name, nameLength, "content-type")) {
        if (mp->part.contentType)
            return EBADMSG;
        if (copy_value(mp, &mp->contentType, in, left, false))
            return ENOMEM;
        mp->part.contentType = &mp->contentType;
    }
    return 0;
}

static void start_part(struct pstrhttp__mp *mp) {
    mp->state = MP_HEADERS;
    mp->lineLength = 0;
    mp->headerBytes = 0;
    mp->hasDisposition = false;
    mp->name = mp->filename = mp->contentType = (pstring_t) { 0 };
    memset(&mp->part, 0, sizeof(mp->part));
}

/* ------------------------------------------------------------------------ */
/* Input                                                                    */
/* ------------------------------------------------------------------------ */

static int emit(struct pstrhttp__mp *mp, const char *data, size_t length) {
    if (mp->state != MP_BODY || length == 0)
        return 0; /* The preamble is dropped */
    return mp->fn(mp->user, &mp->part, data, length);
}

/* Steps the delimiter matcher with `c`. Bytes that turn out not to be
   the delimiter are emitted from `delim`. Returns 1 on a full match, 0,
   or an error. */
static int match(struct pstrhttp__mp *mp, char c) {
    int rc;

    while (mp->matched && c != mp->delim[mp->matched]) {
        size_t keep = mp->fail[mp->matched];

        rc = emit(mp, mp->delim, mp->matched - keep);
        if (rc)
            return rc;
        mp->matched = keep;
    }

    if (c == mp->delim[mp->matched] && ++mp->matched == mp->delimLength) {
        mp->matched = 0;
        return 1;
    }
    return 0;
}

/* After a full delimiter: ends the part, if any. */
static int delimiter(struct pstrhttp__mp *mp) {
    int rc = 0;

    if (mp->state == MP_BODY)
        rc = mp->fn(mp->user, &mp->part, "", 0);
    mp->state = MP_AFTER;
    return rc;
}

/* Scans body or preamble bytes. Plain bytes are emitted as runs of the
   input; returns the bytes used, or sets `mp->error`. */
static size_t scan(struct pstrhttp__mp *mp, const char *data, size_t length) {
    size_t i, run = 0; /* Start of the pending run */
    bool inRun = false;
    int rc = 0;

    for (i = 0; i < length; i++) {
        bool before = mp->matched > 0;

        if (!before && data[i] != mp->delim[0]) {
            if (!inRun)
                run = i, inRun = true;
            continue;
        }

        /* A delimiter may start here: flush the plain bytes first. */
        if (inRun) {
            rc = emit(mp, data + run, i - run);
            inRun = false;
            if (rc)
                break;
        }

        rc = match(mp, data[i]);
        if (rc == 1) {
            rc = delimiter(mp);
            i++;
            break;
        }
        if (rc)
            break;

        /* A failed match that ended with nothing held: `data[i]` is a
           plain byte, and starts a run. */
        if (mp->matched == 0) {
            run = i, inRun = true;
        }
    }

    if (!rc && inRun)
        rc = emit(mp, data + run, i - run);
    if (rc)
        mp->error = rc;
    return i;
}

int pstrhttp__mp_feed(
    struct pstrhttp__mp *mp, const char *data, size_t length
) {
    size_t i = 0;

    while (!mp->error && i < length) {
        char c = data[i];

        switch (mp->state) {
        case MP_PREAMBLE:
        case MP_BODY:
            i += scan(mp, data + i, length - i);
            continue;

        case MP_AFTER:
            if (c == '-')
                mp->state = MP_DASH;
            else if (c == '\r')
                mp->state = MP_CR;
            else if (is_ows(c))
                mp->state = MP_PADDING;
            else
                mp->error = EBADMSG;
            break;

        case MP_DASH:
            if (c == '-')
                mp->state = MP_EPILOGUE;
            else
                mp->error = EBADMSG;
            break;

        case MP_PADDING:
            if (c == '\r')
                mp->state = MP_CR;
            else if (!is_ows(c))
                mp->error = EBADMSG;
            break;

        case MP_CR:
            if (c == '\n')
                start_part(mp);
            else
                mp->error = EBADMSG;
            break;

        case MP_HEADERS:
            if (++mp->headerBytes > PSTRHTTP__MP_HEADERS_MAX)
                mp->error = EBADMSG;
            else if (c == '\r')
                mp->state = MP_HEADER_CR;
            else if (
                c == '\n' || c == '\0' || c == 0x7f
                || ((unsigned char)c < 0x20 && c != '\t')
                || mp->lineLength == sizeof(mp->line)
            )
                mp->error = EBADMSG;
            else
                mp->line[mp->lineLength++] = c;
            break;

        case MP_HEADER_CR:
            if (c != '\n') {
                mp->error = EBADMSG;
                break;
            }
            mp->state = MP_HEADERS;
            mp->error = header_line(mp);
            mp->lineLength = 0;
            break;

        case MP_EPILOGUE:
            return 0; /* Ignored */
        }
        i++;
    }

    return mp->error;
}

int pstrhttp__mp_finish(struct pstrhttp__mp *mp) {
    if (!mp->error && mp->state != MP_EPILOGUE)
        mp->error = EBADMSG;
    return mp->error;
}
