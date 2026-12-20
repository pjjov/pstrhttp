/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Slices and the syntax shared by the parsers. */

#include "tests.h"

#include "proto/syntax.h"

#include <string.h>

static int test_compare(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(pstrhttp__same("Keep-Alive", 10, "keep-alive"));
    PF_ASSERT_ALWAYS(!pstrhttp__same("Keep-Aliv", 9, "keep-alive"));
    PF_ASSERT_ALWAYS(pstrhttp__same("", 0, ""));
    /* ASCII only: U+212A folds to `k`, and '[' isn't '{'. */
    PF_ASSERT_ALWAYS(!pstrhttp__same("\xE2\x84\xAA", 3, "k"));
    PF_ASSERT_ALWAYS(!pstrhttp__same("[", 1, "{"));
    PF_ASSERT_ALWAYS_EQ(pstrhttp__slice(NULL, 0).base.length, (size_t)0);
    return PF_TEST_PASS;
}

static int test_characters(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(pstrhttp__is_token("X-Id_1~", 7));
    PF_ASSERT_ALWAYS(!pstrhttp__is_token("", 0));
    PF_ASSERT_ALWAYS(!pstrhttp__is_token("a b", 3));
    PF_ASSERT_ALWAYS(!pstrhttp__is_token("a\0", 2));
    PF_ASSERT_ALWAYS(!pstrhttp__is_token("\xC3\xA9", 2));

    PF_ASSERT_ALWAYS(pstrhttp__is_value("", 0));
    PF_ASSERT_ALWAYS(pstrhttp__is_value("a\t\xC3\xA9 b", 6));
    PF_ASSERT_ALWAYS(!pstrhttp__is_value("a\r", 2));
    PF_ASSERT_ALWAYS(!pstrhttp__is_value("a\0", 2));
    PF_ASSERT_ALWAYS(!pstrhttp__is_value("\x7F", 1));
    return PF_TEST_PASS;
}

static int test_list(int seed, int i) {
    static const char list[] = " , close,\tkeep-alive ,,a b, ";
    static const char *const items[] = { "close", "keep-alive", "a b" };
    const char *p = list, *end = list + sizeof(list) - 1;
    pstring_t item;
    (void)seed, (void)i;

    for (size_t k = 0; k < 3; k++) {
        PF_ASSERT_ALWAYS(pstrhttp__next_item(&p, end, &item));
        PF_ASSERT_ALWAYS_EQ(pstrequals(&item, items[k], 0), PSTRING_TRUE);
    }
    PF_ASSERT_ALWAYS(!pstrhttp__next_item(&p, end, &item));
    PF_ASSERT_ALWAYS(!pstrhttp__next_item(&p, end, &item));
    return PF_TEST_PASS;
}

static int test_number(int seed, int i) {
    static const char *const bad[] = {
        "", "-1", "+1", " 1", "1 ", "1,1", "0x1", "18446744073709551616",
    };
    uint64_t n = 0;
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS(pstrhttp__number("007", 3, &n));
    PF_ASSERT_ALWAYS_EQ(n, (uint64_t)7);
    PF_ASSERT_ALWAYS(pstrhttp__number("18446744073709551615", 20, &n));
    PF_ASSERT_ALWAYS_EQ(n, UINT64_MAX);
    for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++)
        PF_ASSERT_ALWAYS(!pstrhttp__number(bad[k], strlen(bad[k]), &n));
    return PF_TEST_PASS;
}

static int test_escapes(int seed, int i) {
    char out[3];
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(pstrhttp__unescape("%4a", 3), 'J');
    PF_ASSERT_ALWAYS_EQ(pstrhttp__unescape("%fF", 3), 0xFF);
    PF_ASSERT_ALWAYS_EQ(pstrhttp__unescape("%00", 3), 0);
    PF_ASSERT_ALWAYS_EQ(pstrhttp__unescape("%4a", 2), -1);
    PF_ASSERT_ALWAYS_EQ(pstrhttp__unescape("%g0", 3), -1);

    PF_ASSERT_ALWAYS(
        pstrhttp__escape(out, '/', PSTRHTTP__PATH_SAFE) == out + 1
    );
    PF_ASSERT_ALWAYS_EQ(out[0], '/');
    PF_ASSERT_ALWAYS(
        pstrhttp__escape(out, '\xE9', PSTRHTTP__PATH_SAFE) == out + 3
    );
    PF_ASSERT_ALWAYS(memcmp(out, "%E9", 3) == 0);
    PF_ASSERT_ALWAYS(pstrhttp__escape(out, '\0', "") == out + 3);
    return PF_TEST_PASS;
}

const pf_test_t syntax_tests[] = {
    { test_compare, "compare" }, { test_characters, "characters" },
    { test_list, "list" },       { test_number, "number" },
    { test_escapes, "escapes" }, { 0 },
};
