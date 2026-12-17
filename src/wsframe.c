/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket framing and handshake helpers, see wsframe.h. */

#include "wsframe.h"

#include <errno.h>
#include <pstring/transform.h>
#include <string.h>

/** A message buffer grown past this is released after the message. */
#define KEEP_MAX ((size_t)64 << 10)

/* ------------------------------------------------------------------------ */
/* UTF-8                                                                    */
/* ------------------------------------------------------------------------ */

bool pstrhttp__utf8_feed(
    struct pstrhttp__utf8 *u, const char *data, size_t length
) {
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)data[i];

        if (u->need) {
            if (c < u->lo || c > u->hi)
                return false;
            u->lo = 0x80;
            u->hi = 0xBF;
            u->need--;
            continue;
        }

        /* Lead byte: the range of the first continuation byte rules out
           overlong forms (E0, F0), surrogates (ED) and > U+10FFFF (F4). */
        u->lo = 0x80;
        u->hi = 0xBF;
        if (c < 0x80)
            continue;
        if (c >= 0xC2 && c <= 0xDF) {
            u->need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            u->need = 2;
            if (c == 0xE0)
                u->lo = 0xA0;
            else if (c == 0xED)
                u->hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            u->need = 3;
            if (c == 0xF0)
                u->lo = 0x90;
            else if (c == 0xF4)
                u->hi = 0x8F;
        } else {
            return false;
        }
    }
    return true;
}

bool pstrhttp__utf8_valid(const char *data, size_t length) {
    struct pstrhttp__utf8 u = { 0 };
    return pstrhttp__utf8_feed(&u, data, length) && pstrhttp__utf8_done(&u);
}

/* ------------------------------------------------------------------------ */
/* Close frames                                                             */
/* ------------------------------------------------------------------------ */

bool pstrhttp__ws_code_valid(int code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014)
        || (code >= 3000 && code <= 4999);
}

bool pstrhttp__wsf_close_parse(
    const char *data,
    size_t length,
    int *code,
    const char **reason,
    size_t *reasonLength
) {
    *code = PSTRHTTP__WS_NO_STATUS;
    *reason = data;
    *reasonLength = 0;

    if (length == 0)
        return true;
    if (length == 1)
        return false;

    *code = ((unsigned char)data[0] << 8) | (unsigned char)data[1];
    *reason = data + 2;
    *reasonLength = length - 2;
    return pstrhttp__ws_code_valid(*code)
        && pstrhttp__utf8_valid(data + 2, length - 2);
}

/* ------------------------------------------------------------------------ */
/* Parser                                                                   */
/* ------------------------------------------------------------------------ */

int pstrhttp__wsf_init(
    struct pstrhttp__wsf *p,
    size_t maxMessage,
    allocator_t *alloc,
    pstrhttp__wsf_fn *fn,
    void *user
) {
    memset(p, 0, sizeof(*p));
    p->fn = fn;
    p->user = user;
    p->alloc = alloc;
    p->maxMessage = maxMessage;
    p->headerNeed = 2;
    return pstralloc(&p->data, 256, alloc) ? ENOMEM : 0;
}

void pstrhttp__wsf_free(struct pstrhttp__wsf *p) { pstrfree(&p->data); }

static int fail(struct pstrhttp__wsf *p, int error, int code) {
    p->error = error;
    p->closeCode = code;
    return error;
}

static bool is_control(int opcode) { return opcode >= 0x8; }

/* Checks the first two bytes. Returns 0 or the error. */
static int check_start(struct pstrhttp__wsf *p) {
    unsigned b0 = p->header[0], b1 = p->header[1];
    int opcode = (int)(b0 & 0x0F);
    unsigned len7 = b1 & 0x7F;

    /* No extension was negotiated, so RSV bits must be clear. */
    if (b0 & 0x70)
        return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
    /* Clients must mask every frame. */
    if (!(b1 & 0x80))
        return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);

    switch (opcode) {
    case PSTRHTTP__WS_CONT:
        if (!p->message)
            return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
        break;
    case PSTRHTTP__WS_TEXT:
    case PSTRHTTP__WS_BINARY:
        if (p->message)
            return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
        break;
    case PSTRHTTP__WS_CLOSE:
    case PSTRHTTP__WS_PING:
    case PSTRHTTP__WS_PONG:
        /* Control frames are short and never fragmented. */
        if (!(b0 & 0x80) || len7 > PSTRHTTP__WS_CONTROL_MAX)
            return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
        break;
    default:
        return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
    }

    p->opcode = opcode;
    p->fin = (b0 & 0x80) != 0;
    p->headerNeed = 2 + (len7 == 126 ? 2 : len7 == 127 ? 8 : 0) + 4;
    return 0;
}

/* The header is complete: reads the length and mask and starts the
   frame. */
static int start_frame(struct pstrhttp__wsf *p) {
    const unsigned char *h = p->header;
    unsigned len7 = h[1] & 0x7F;
    size_t at = 2;
    uint64_t length = len7;

    if (len7 == 126) {
        length = ((uint64_t)h[2] << 8) | h[3];
        at = 4;
    } else if (len7 == 127) {
        length = 0;
        for (int i = 0; i < 8; i++)
            length = (length << 8) | h[2 + i];
        at = 10;
        if (length >> 63)
            return fail(p, EBADMSG, PSTRHTTP__WS_PROTOCOL);
    }
    memcpy(p->mask, h + at, 4);

    if (!is_control(p->opcode)) {
        size_t have = p->message ? pstrlen(&p->data) : 0;

        if (length > p->maxMessage || have > p->maxMessage - length)
            return fail(p, EMSGSIZE, PSTRHTTP__WS_TOO_BIG);
        if (!p->message) {
            p->message = p->opcode;
            memset(&p->utf8, 0, sizeof(p->utf8));
            pstrcut(&p->data, 0, 0);
        }
    }

    p->remaining = length;
    p->position = 0;
    p->controlLength = 0;
    return 0;
}

/* Unmasks `n` bytes into `out`. */
static void unmask(
    struct pstrhttp__wsf *p, char *out, const char *in, size_t n
) {
    for (size_t i = 0; i < n; i++)
        out[i] = (char)(in[i] ^ p->mask[(p->position + i) & 3]);
    p->position += n;
}

static int payload(struct pstrhttp__wsf *p, const char *data, size_t n) {
    if (is_control(p->opcode)) {
        unmask(p, p->control + p->controlLength, data, n);
        p->controlLength += n;
        return 0;
    }

    {
        size_t at = pstrlen(&p->data);

        if (pstrcatb(&p->data, data, n))
            return fail(p, ENOMEM, PSTRHTTP__WS_INTERNAL);
        unmask(p, pstrbuf(&p->data) + at, data, n);

        /* Fail fast: invalid text is refused as soon as it arrives. */
        if (p->message == PSTRHTTP__WS_TEXT
            && !pstrhttp__utf8_feed(&p->utf8, pstrbuf(&p->data) + at, n))
            return fail(p, EBADMSG, PSTRHTTP__WS_INVALID_DATA);
    }
    return 0;
}

static int end_frame(struct pstrhttp__wsf *p) {
    int rc;

    p->headerLength = 0;
    p->headerNeed = 2;

    if (is_control(p->opcode)) {
        if (p->opcode == PSTRHTTP__WS_CLOSE) {
            const char *reason;
            size_t reasonLength;
            int code;

            if (!pstrhttp__wsf_close_parse(
                    p->control, p->controlLength, &code, &reason, &reasonLength
                ))
                return fail(
                    p,
                    EBADMSG,
                    p->controlLength > 2 && pstrhttp__ws_code_valid(code)
                        ? PSTRHTTP__WS_INVALID_DATA
                        : PSTRHTTP__WS_PROTOCOL
                );
        }
        rc = p->fn(p->user, p->opcode, p->control, p->controlLength);
        return rc ? fail(p, rc, PSTRHTTP__WS_INTERNAL) : 0;
    }

    if (!p->fin)
        return 0;

    if (p->message == PSTRHTTP__WS_TEXT && !pstrhttp__utf8_done(&p->utf8))
        return fail(p, EBADMSG, PSTRHTTP__WS_INVALID_DATA);

    rc = p->fn(p->user, p->message, pstrbuf(&p->data), pstrlen(&p->data));
    p->message = 0;

    /* Don't keep a large buffer for the next small message. */
    if (pstrcap(&p->data) > KEEP_MAX) {
        pstrfree(&p->data);
        if (pstralloc(&p->data, 256, p->alloc) && !rc)
            return fail(p, ENOMEM, PSTRHTTP__WS_INTERNAL);
    } else {
        pstrcut(&p->data, 0, 0);
    }
    return rc ? fail(p, rc, PSTRHTTP__WS_INTERNAL) : 0;
}

int pstrhttp__wsf_feed(
    struct pstrhttp__wsf *p, const char *data, size_t length
) {
    size_t i = 0;
    int rc;

    if (p->error)
        return p->error;

    while (i < length) {
        if (p->headerLength < p->headerNeed) {
            p->header[p->headerLength++] = (unsigned char)data[i++];

            if (p->headerLength == 2 && (rc = check_start(p)))
                return rc;
            if (p->headerLength < p->headerNeed)
                continue;
            if ((rc = start_frame(p)))
                return rc;
        } else {
            size_t n = length - i;

            if (n > p->remaining)
                n = (size_t)p->remaining;
            if ((rc = payload(p, data + i, n)))
                return rc;
            i += n;
            p->remaining -= n;
        }

        if (p->headerLength == p->headerNeed && p->remaining == 0
            && (rc = end_frame(p)))
            return rc;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Encoder                                                                  */
/* ------------------------------------------------------------------------ */

size_t pstrhttp__wsf_header(unsigned char *out, int opcode, uint64_t length) {
    out[0] = (unsigned char)(0x80 | (opcode & 0x0F));
    if (length < 126) {
        out[1] = (unsigned char)length;
        return 2;
    }
    if (length <= 0xFFFF) {
        out[1] = 126;
        out[2] = (unsigned char)(length >> 8);
        out[3] = (unsigned char)length;
        return 4;
    }
    out[1] = 127;
    for (int i = 0; i < 8; i++)
        out[2 + i] = (unsigned char)(length >> (56 - 8 * i));
    return 10;
}

/* ------------------------------------------------------------------------ */
/* Handshake                                                                */
/* ------------------------------------------------------------------------ */

static const char
    b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

bool pstrhttp__ws_key_valid(const char *key, size_t length) {
    const char *last;

    /* 16 bytes: 22 characters and "==". The last character carries 2
       bits, so its low 4 bits are zero: one of "AQgw". */
    if (length != 24 || key[22] != '=' || key[23] != '=')
        return false;
    for (size_t i = 0; i < 22; i++) {
        if (!key[i] || !strchr(b64, key[i]))
            return false;
    }
    last = strchr(b64, key[21]);
    return ((last - b64) & 0x0F) == 0;
}

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_block(uint32_t h[5], const unsigned char *block) {
    uint32_t w[80], a, b, c, d, e;

    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[4 * i] << 24)
            | ((uint32_t)block[4 * i + 1] << 16)
            | ((uint32_t)block[4 * i + 2] << 8) | block[4 * i + 3];
    for (int i = 16; i < 80; i++)
        w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k, t;

        if (i < 20)
            f = (b & c) | (~b & d), k = 0x5A827999;
        else if (i < 40)
            f = b ^ c ^ d, k = 0x6ED9EBA1;
        else if (i < 60)
            f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
        else
            f = b ^ c ^ d, k = 0xCA62C1D6;

        t = ROL(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = ROL(b, 30);
        b = a;
        a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

void pstrhttp__sha1(const void *data, size_t length, unsigned char *out) {
    uint32_t h[5] = {
        0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0
    };
    const unsigned char *in = data;
    unsigned char block[64];
    uint64_t bits = (uint64_t)length * 8;
    size_t rest;

    for (; length >= 64; in += 64, length -= 64)
        sha1_block(h, in);

    /* Padding: 0x80, zeros, the length in bits; one or two blocks. */
    rest = length;
    memset(block, 0, sizeof(block));
    memcpy(block, in, rest);
    block[rest] = 0x80;
    if (rest >= 56) {
        sha1_block(h, block);
        memset(block, 0, sizeof(block));
    }
    for (int i = 0; i < 8; i++)
        block[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha1_block(h, block);

    for (int i = 0; i < 5; i++) {
        out[4 * i] = (unsigned char)(h[i] >> 24);
        out[4 * i + 1] = (unsigned char)(h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(h[i] >> 8);
        out[4 * i + 3] = (unsigned char)h[i];
    }
}

void pstrhttp__ws_accept(const char *key, size_t length, char *out) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[21];
    char input[64 + sizeof(guid)];
    size_t n = 0;

    /* Keys are checked before: 24 bytes. */
    if (length > 64)
        length = 64;
    memcpy(input, key, length);
    memcpy(input + length, guid, sizeof(guid) - 1);
    pstrhttp__sha1(input, length + sizeof(guid) - 1, digest);

    /* 20 bytes: six groups of 3, then 2 bytes and one '='. */
    digest[20] = 0;
    for (size_t i = 0; i < 21; i += 3) {
        uint32_t v = ((uint32_t)digest[i] << 16)
            | ((uint32_t)digest[i + 1] << 8) | (i + 2 < 21 ? digest[i + 2] : 0);

        out[n++] = b64[(v >> 18) & 63];
        out[n++] = b64[(v >> 12) & 63];
        out[n++] = b64[(v >> 6) & 63];
        out[n++] = b64[v & 63];
    }
    out[PSTRHTTP__WS_ACCEPT_LENGTH - 1] = '=';
    out[PSTRHTTP__WS_ACCEPT_LENGTH] = '\0';
}
