/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  WebSocket framing: SHA-1, handshake keys, UTF-8, the frame parser
    (fed whole and byte by byte) and the header encoder. */

#include "tests.h"

#include "wsframe.h"

#include <allocator_std.h>
#include <errno.h>
#include <pstring/format.h>
#include <pstring/transform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* SHA-1 and handshake                                                      */
/* ------------------------------------------------------------------------ */

static bool sha1_is(const char *input, size_t length, const char *hex) {
    unsigned char digest[20];
    char got[41];

    pstrhttp__sha1(input, length, digest);
    for (int i = 0; i < 20; i++)
        snprintf(got + 2 * i, 3, "%02x", digest[i]);
    if (strcmp(got, hex) != 0) {
        fprintf(
            stderr, "# sha1 %zu bytes: %s, expected %s\n", length, got, hex
        );
        return false;
    }
    return true;
}

static int test_sha1(int seed, int i) {
    static const char
        abc56[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    char *million;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(
        sha1_is("", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709")
    );
    PF_ASSERT_ALWAYS(
        sha1_is("abc", 3, "a9993e364706816aba3e25717850c26c9cd0d89d")
    );
    /* 56 bytes: the padding needs a second block. */
    PF_ASSERT_ALWAYS(sha1_is(
        abc56, sizeof(abc56) - 1, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"
    ));

    million = malloc(1000000);
    PF_ASSERT_ALWAYS(million != NULL);
    memset(million, 'a', 1000000);
    PF_ASSERT_ALWAYS(
        sha1_is(million, 1000000, "34aa973cd4c4daa4f61eeb2bdbad27316534016f")
    );
    free(million);
    return PF_TEST_PASS;
}

static int test_handshake_key(int seed, int i) {
    static const char key[] = "dGhlIHNhbXBsZSBub25jZQ==";
    char accept[PSTRHTTP__WS_ACCEPT_LENGTH + 1];
    (void)seed, (void)i;

    /* The example of RFC 6455, 1.3. */
    pstrhttp__ws_accept(key, 24, accept);
    PF_ASSERT_ALWAYS_STR_EQ(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    PF_ASSERT_ALWAYS(pstrhttp__ws_key_valid(key, 24));
    PF_ASSERT_ALWAYS(pstrhttp__ws_key_valid("AAAAAAAAAAAAAAAAAAAAAA==", 24));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("dGhlIHNhbXBsZSBub25jZQ=", 23));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("dGhlIHNhbXBsZSBub25jZQ===", 25));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("dGhlIHNhbXBsZSBub25jZR==", 24));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("dGhlIHNhbXBs*SBub25jZQ==", 24));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("dGhlIHNhbXBsZSBub25jZQAA", 24));
    PF_ASSERT_ALWAYS(!pstrhttp__ws_key_valid("", 0));
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* UTF-8                                                                    */
/* ------------------------------------------------------------------------ */

static int test_utf8(int seed, int i) {
    static const char *const good[] = {
        "",
        "ascii",
        "\xC2\x80",
        "\xDF\xBF",
        "\xE0\xA0\x80",
        "\xED\x9F\xBF",
        "\xEE\x80\x80",
        "\xEF\xBF\xBF",
        "\xF0\x90\x80\x80",
        "\xF4\x8F\xBF\xBF",
        "κόσμε",
    };
    static const char *const bad[] = {
        "\x80",
        "\xBF",
        "\xC0\x80",
        "\xC1\xBF",
        "\xC2",
        "\xC2\x41",
        "\xE0\x80\x80",
        "\xE0\x9F\xBF",
        "\xED\xA0\x80",
        "\xED\xBF\xBF",
        "\xF0\x80\x80\x80",
        "\xF0\x8F\xBF\xBF",
        "\xF4\x90\x80\x80",
        "\xF5",
        "\xFF",
        "\xE2\x82",
        "a\xF0\x90\x80",
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(good) / sizeof(*good); k++)
        PF_ASSERT_ALWAYS(pstrhttp__utf8_valid(good[k], strlen(good[k])));
    for (size_t k = 0; k < sizeof(bad) / sizeof(*bad); k++) {
        if (pstrhttp__utf8_valid(bad[k], strlen(bad[k]))) {
            fprintf(stderr, "# accepted invalid UTF-8 #%zu\n", k);
            return PF_TEST_FAIL;
        }
    }

    /* Split anywhere, fed in pieces. */
    {
        static const char euro[] = "\xE2\x82\xAC";
        struct pstrhttp__utf8 u = { 0 };

        PF_ASSERT_ALWAYS(pstrhttp__utf8_feed(&u, euro, 1));
        PF_ASSERT_ALWAYS(!pstrhttp__utf8_done(&u));
        PF_ASSERT_ALWAYS(pstrhttp__utf8_feed(&u, euro + 1, 2));
        PF_ASSERT_ALWAYS(pstrhttp__utf8_done(&u));
    }
    return PF_TEST_PASS;
}

/* ------------------------------------------------------------------------ */
/* Parser                                                                   */
/* ------------------------------------------------------------------------ */

/* Appends a masked client frame to `out`. `b0` is the first byte as
   sent (FIN, RSV, opcode); `masked` false omits the mask. */
static void frame_raw(
    pstring_t *out, unsigned b0, bool masked, const char *payload, size_t length
) {
    static const unsigned char mask[4] = { 0x37, 0xFA, 0x21, 0x3D };
    unsigned char h[14];
    size_t n;

    n = pstrhttp__wsf_header(h, 0, length);
    h[0] = (unsigned char)b0;
    if (masked)
        h[1] |= 0x80;
    PF_ASSERT_ALWAYS_EQ(pstrcatb(out, (const char *)h, n), 0);
    if (masked)
        PF_ASSERT_ALWAYS_EQ(pstrcatb(out, (const char *)mask, 4), 0);
    for (size_t k = 0; k < length; k++) {
        char c = (char)(payload[k] ^ (masked ? mask[k & 3] : 0));
        PF_ASSERT_ALWAYS_EQ(pstrcatb(out, &c, 1), 0);
    }
}

static void frame(
    pstring_t *out, bool fin, int opcode, const char *payload, size_t length
) {
    frame_raw(out, (fin ? 0x80u : 0) | (unsigned)opcode, true, payload, length);
}

static void frames(pstring_t *out, bool fin, int opcode, const char *text) {
    frame(out, fin, opcode, text, strlen(text));
}

struct events {
    pstring_t log;
    int stopAt; /* Return an error on this event (1-based), 0 never */
    int count;
};

static int on_event(void *user, int opcode, const char *data, size_t length) {
    struct events *e = user;
    static const char names[] = "?TB?????CPO";

    pstrfmt(
        &e->log,
        "%c%zu:%.*s|",
        opcode <= 0xA ? names[opcode] : '?',
        length,
        (int)(length > 16 ? 16 : length),
        data
    );
    return ++e->count == e->stopAt ? ECANCELED : 0;
}

/* Parses `input` whole, then byte by byte; both must give `log` and
   `error`, and `code` when there is an error. */
static bool parses(
    const pstring_t *input,
    size_t maxMessage,
    const char *log,
    int error,
    int code
) {
    bool ok = true;

    for (int mode = 0; mode < 2 && ok; mode++) {
        struct pstrhttp__wsf p;
        struct events e = { 0 };
        int rc = 0;

        PF_ASSERT_ALWAYS_EQ(pstralloc(&e.log, 64, &standard_allocator), 0);
        PF_ASSERT_ALWAYS_EQ(
            pstrhttp__wsf_init(
                &p, maxMessage, &standard_allocator, on_event, &e
            ),
            0
        );

        if (mode == 0) {
            rc = pstrhttp__wsf_feed(&p, pstrbuf(input), pstrlen(input));
        } else {
            for (size_t k = 0; k < pstrlen(input) && !rc; k++)
                rc = pstrhttp__wsf_feed(&p, pstrbuf(input) + k, 1);
        }

        ok = rc == error && strcmp(pstrbuf(&e.log), log) == 0
            && (!error || p.closeCode == code);
        if (!ok)
            fprintf(
                stderr,
                "# %s: rc %d code %d log \"%s\", expected %d %d \"%s\"\n",
                mode ? "bytes" : "whole",
                rc,
                p.closeCode,
                pstrbuf(&e.log),
                error,
                code,
                log
            );

        /* Errors stick. */
        if (rc && pstrhttp__wsf_feed(&p, "x", 1) != rc)
            ok = false;

        pstrhttp__wsf_free(&p);
        pstrfree(&e.log);
    }
    return ok;
}

static pstring_t input(void) {
    pstring_t s = { 0 };
    PF_ASSERT_ALWAYS_EQ(pstralloc(&s, 64, &standard_allocator), 0);
    return s;
}

static int test_parse_messages(int seed, int i) {
    pstring_t in = input();
    char big[70000];
    (void)seed, (void)i;

    frames(&in, true, PSTRHTTP__WS_TEXT, "hello");
    frames(&in, true, PSTRHTTP__WS_BINARY, "");
    /* Fragments with a ping in between. */
    frames(&in, false, PSTRHTTP__WS_TEXT, "frag");
    frames(&in, true, PSTRHTTP__WS_PING, "p1");
    frames(&in, false, PSTRHTTP__WS_CONT, "men");
    frames(&in, true, PSTRHTTP__WS_CONT, "ted");
    frames(&in, true, PSTRHTTP__WS_PONG, "");
    PF_ASSERT_ALWAYS(
        parses(&in, 1 << 20, "T5:hello|B0:|P2:p1|T10:fragmented|O0:|", 0, 0)
    );

    /* 16- and 64-bit lengths. */
    pstrcut(&in, 0, 0);
    memset(big, 'x', sizeof(big));
    frame(&in, true, PSTRHTTP__WS_BINARY, big, 300);
    frame(&in, true, PSTRHTTP__WS_BINARY, big, sizeof(big));
    PF_ASSERT_ALWAYS(parses(
        &in, 1 << 20, "B300:xxxxxxxxxxxxxxxx|B70000:xxxxxxxxxxxxxxxx|", 0, 0
    ));

    /* A character split across fragments; a close with a reason. */
    pstrcut(&in, 0, 0);
    frames(&in, false, PSTRHTTP__WS_TEXT, "\xE2\x82");
    frames(&in, true, PSTRHTTP__WS_CONT, "\xAC");
    frame(
        &in,
        true,
        PSTRHTTP__WS_CLOSE,
        "\x03\xE8"
        "bye",
        5
    );
    frames(&in, true, PSTRHTTP__WS_CLOSE, "");
    PF_ASSERT_ALWAYS(parses(
        &in,
        1 << 20,
        "T3:\xE2\x82\xAC|C5:\x03\xE8"
        "bye|C0:|",
        0,
        0
    ));

    /* Exactly at the limit, across fragments. */
    pstrcut(&in, 0, 0);
    frames(&in, false, PSTRHTTP__WS_BINARY, "12345");
    frames(&in, true, PSTRHTTP__WS_CONT, "67890");
    PF_ASSERT_ALWAYS(parses(&in, 10, "B10:1234567890|", 0, 0));

    /* The callback stops the parser. */
    pstrcut(&in, 0, 0);
    frames(&in, true, PSTRHTTP__WS_TEXT, "a");
    frames(&in, true, PSTRHTTP__WS_TEXT, "b");
    {
        struct pstrhttp__wsf p;
        struct events e = { .stopAt = 1 };

        PF_ASSERT_ALWAYS_EQ(pstralloc(&e.log, 64, &standard_allocator), 0);
        PF_ASSERT_ALWAYS_EQ(
            pstrhttp__wsf_init(&p, 100, &standard_allocator, on_event, &e), 0
        );
        PF_ASSERT_ALWAYS_EQ(
            pstrhttp__wsf_feed(&p, pstrbuf(&in), pstrlen(&in)), ECANCELED
        );
        PF_ASSERT_ALWAYS_STR_EQ(pstrbuf(&e.log), "T1:a|");
        pstrhttp__wsf_free(&p);
        pstrfree(&e.log);
    }

    pstrfree(&in);
    return PF_TEST_PASS;
}

static int test_parse_errors(int seed, int i) {
    static const int P = PSTRHTTP__WS_PROTOCOL;
    pstring_t in = input();
    char ping[126];
    (void)seed, (void)i;

#define EXPECT(log, error, code)                             \
    do {                                                     \
        PF_ASSERT_ALWAYS(parses(&in, 10, log, error, code)); \
        pstrcut(&in, 0, 0);                                  \
    } while (0)

    /* Unmasked, RSV bits, reserved opcodes. */
    frame_raw(&in, 0x81, false, "a", 1);
    EXPECT("", EBADMSG, P);
    frame_raw(&in, 0xC1, true, "a", 1);
    EXPECT("", EBADMSG, P);
    frame_raw(&in, 0x83, true, "a", 1);
    EXPECT("", EBADMSG, P);
    frame_raw(&in, 0x8B, true, "a", 1);
    EXPECT("", EBADMSG, P);

    /* Fragmentation: continuation first, a new message inside one, a
       fragmented control frame, a long control frame. */
    frames(&in, true, PSTRHTTP__WS_CONT, "a");
    EXPECT("", EBADMSG, P);
    frames(&in, false, PSTRHTTP__WS_TEXT, "a");
    frames(&in, true, PSTRHTTP__WS_TEXT, "b");
    EXPECT("", EBADMSG, P);
    frames(&in, false, PSTRHTTP__WS_PING, "a");
    EXPECT("", EBADMSG, P);
    memset(ping, 'p', sizeof(ping));
    frame(&in, true, PSTRHTTP__WS_PING, ping, 126);
    EXPECT("", EBADMSG, P);

    /* 64-bit length with the top bit set. */
    {
        static const unsigned char h[] = { 0x82, 0xFF, 0x80, 0, 0, 0, 0,
                                           0,    0,    0,    1, 2, 3, 4 };
        pstrcatb(&in, (const char *)h, sizeof(h));
        EXPECT("", EBADMSG, P);
    }

    /* Over the limit: one frame, or the sum of fragments. */
    frames(&in, true, PSTRHTTP__WS_BINARY, "12345678901");
    EXPECT("", EMSGSIZE, PSTRHTTP__WS_TOO_BIG);
    frames(&in, false, PSTRHTTP__WS_BINARY, "123456");
    frames(&in, true, PSTRHTTP__WS_CONT, "78901");
    EXPECT("", EMSGSIZE, PSTRHTTP__WS_TOO_BIG);

    /* Invalid UTF-8 fails at once, before the end of the message; a
       message ending inside a character too. */
    frames(&in, false, PSTRHTTP__WS_TEXT, "a\xC0");
    EXPECT("", EBADMSG, PSTRHTTP__WS_INVALID_DATA);
    frames(&in, true, PSTRHTTP__WS_TEXT, "a\xE2\x82");
    EXPECT("", EBADMSG, PSTRHTTP__WS_INVALID_DATA);
    /* Binary messages aren't checked. */
    frames(&in, true, PSTRHTTP__WS_BINARY, "\xC0");
    EXPECT("B1:\xC0|", 0, 0);

    /* Close payloads. */
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x03", 1);
    EXPECT("", EBADMSG, P);
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x03\xED", 2); /* 1005 */
    EXPECT("", EBADMSG, P);
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x03\xE7", 2); /* 999 */
    EXPECT("", EBADMSG, P);
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x13\x88", 2); /* 5000 */
    EXPECT("", EBADMSG, P);
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x03\xE8\xFF", 3);
    EXPECT("", EBADMSG, PSTRHTTP__WS_INVALID_DATA);
    frame(&in, true, PSTRHTTP__WS_CLOSE, "\x0B\xB8", 2); /* 3000 */
    EXPECT("C2:\x0B\xB8|", 0, 0);

#undef EXPECT
    pstrfree(&in);
    return PF_TEST_PASS;
}

static int test_frame_header(int seed, int i) {
    static const struct {
        uint64_t length;
        size_t size;
        unsigned char b1;
    } cases[] = {
        { 0, 2, 0 },       { 125, 2, 125 },    { 126, 4, 126 },
        { 65535, 4, 126 }, { 65536, 10, 127 }, { (uint64_t)1 << 40, 10, 127 },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(*cases); k++) {
        unsigned char h[PSTRHTTP__WS_HEADER_MAX];
        uint64_t back = 0;
        size_t n = pstrhttp__wsf_header(
            h, PSTRHTTP__WS_BINARY, cases[k].length
        );

        PF_ASSERT_ALWAYS_EQ(n, cases[k].size);
        PF_ASSERT_ALWAYS_EQ(h[0], 0x82);
        PF_ASSERT_ALWAYS_EQ(h[1], cases[k].b1);
        if (n == 2)
            back = h[1];
        for (size_t b = 2; b < n; b++)
            back = (back << 8) | h[b];
        PF_ASSERT_ALWAYS_EQ(back, cases[k].length);
    }
    return PF_TEST_PASS;
}

/* clang-format off */
const pf_test_t wsframe_tests[] = {
    { test_sha1, "sha1" },
    { test_handshake_key, "handshake_key" },
    { test_utf8, "utf8" },
    { test_parse_messages, "parse_messages" },
    { test_parse_errors, "parse_errors" },
    { test_frame_header, "frame_header" },
    { 0 },
};
/* clang-format on */
