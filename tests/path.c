/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Pattern checks and request path normalization. */

#include "tests.h"

#include "core/path.h"

#include <errno.h>
#include <string.h>

static int normalize(const char *in, char *out, size_t *len) {
    return pstrhttp__path_normalize(out, len, in, strlen(in));
}

static int test_normalize_valid(int seed, int i) {
    static const char *const cases[][2] = {
        { "/", "/" },
        { "//", "/" },
        { "/a/b/", "/a/b" },
        { "/a//b", "/a/b" },
        { "/a/./b", "/a/b" },
        { "/a/../b", "/b" },
        { "/a/b/..", "/a" },
        { "/a/%2E%2e", "/" },
        { "/%41", "/A" },
        { "/a%20b", "/a b" },
        { "/a?x=/../..", "/a" },
        { "/a#frag", "/a" },
        { "/a/.../b", "/a/.../b" },
        { "/caf%C3%A9", "/caf\xc3\xa9" },
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        char out[64];
        size_t len = 0;

        PF_ASSERT_ALWAYS_EQ(normalize(cases[k][0], out, &len), 0);
        PF_ASSERT_ALWAYS_STR_EQ(out, cases[k][1]);
        PF_ASSERT_ALWAYS_EQ(len, strlen(cases[k][1]));
    }
    return PF_TEST_PASS;
}

static int test_normalize_invalid(int seed, int i) {
    static const char *const cases[] = {
        "a",      "*",    "/..",  "/a/../..", "/%2e%2E", "/%2F",
        "/a%2fb", "/%00", "/%G0", "/%4",      "/%",
    };
    (void)seed, (void)i;

    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        char out[64];
        size_t len = 0;

        PF_ASSERT_ALWAYS_EQ(normalize(cases[k], out, &len), EINVAL);
    }

    /* Empty input and embedded NUL bytes. */
    {
        char out[8];
        size_t len;
        PF_ASSERT_ALWAYS_EQ(pstrhttp__path_normalize(out, &len, "", 0), EINVAL);
        PF_ASSERT_ALWAYS_EQ(
            pstrhttp__path_normalize(out, &len, "/a\0b", 4), EINVAL
        );
    }
    return PF_TEST_PASS;
}

static int check(const char *pattern, bool allowRest) {
    const char *why = NULL;
    int rc = pstrhttp__pattern_check(pattern, strlen(pattern), allowRest, &why);
    PF_ASSERT_ALWAYS(rc == 0 || why != NULL);
    return rc;
}

static int test_pattern_check(int seed, int i) {
    (void)seed, (void)i;

    PF_ASSERT_ALWAYS_EQ(check("", false), 0);
    PF_ASSERT_ALWAYS_EQ(check("/", false), 0);
    PF_ASSERT_ALWAYS_EQ(check("users", false), 0);
    PF_ASSERT_ALWAYS_EQ(check("/users/:id/", false), 0);
    PF_ASSERT_ALWAYS_EQ(check("/a:b/c*", false), 0);
    PF_ASSERT_ALWAYS_EQ(check("/files/*rest", true), 0);

    PF_ASSERT_ALWAYS_EQ(check("/files/*rest", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/a/*r/b", true), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/:", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/*", true), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/:a-b", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/a?b", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/a%20b", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/a\tb", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/./a", false), EINVAL);
    PF_ASSERT_ALWAYS_EQ(check("/a/..", false), EINVAL);
    return PF_TEST_PASS;
}

const pf_test_t path_tests[] = {
    { test_normalize_valid, "normalize_valid" },
    { test_normalize_invalid, "normalize_invalid" },
    { test_pattern_check, "pattern_check" },
    { 0 },
};
