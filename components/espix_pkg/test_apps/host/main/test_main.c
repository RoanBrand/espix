/* Versions, control files, and what a wish needs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "pkg.h"

#define CHIP "esp32s31"

void setUp(void) {}
void tearDown(void) {}

/* What dpkg --compare-versions says of each pair. */
static void test_versions(void)
{
    static const struct { const char *a, *b; int is; } v[] = {
        { "1.0-1", "1.0-1", 0 },     { "1.0-1", "1.0-2", -1 },    { "1.9", "1.10", -1 },       { "1.0~rc1", "1.0", -1 },
        { "1.0~~", "1.0~", -1 },     { "1.0a", "1.0", 1 },        { "1.0a", "1.0+", -1 },      { "1:0.1", "9.9", 1 },
        { "1.0", "1.0-0", 0 },       { "1.001", "1.1", 0 },       { "1.0-1", "1.0-1+b1", -1 }, { "2.38.1-5", "2.38-5", 1 },
        { "0.6.0", "0.6.0-dev", -1 }, { "1.2.3-1", "1.2.3-10", -1 },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        const int d = pkg_version_cmp(v[i].a, v[i].b), back = pkg_version_cmp(v[i].b, v[i].a);
        TEST_ASSERT_EQUAL_MESSAGE(v[i].is, (d > 0) - (d < 0), v[i].a);
        TEST_ASSERT_EQUAL_MESSAGE(-v[i].is, (back > 0) - (back < 0), v[i].b);
    }
}

static void test_names(void)
{
    TEST_ASSERT_TRUE(pkg_name_ok("libsdl2-mixer"));
    TEST_ASSERT_TRUE(pkg_name_ok("g++"));
    TEST_ASSERT_FALSE(pkg_name_ok("x"));
    TEST_ASSERT_FALSE(pkg_name_ok("../etc"));
    TEST_ASSERT_FALSE(pkg_name_ok("Upper"));
    TEST_ASSERT_FALSE(pkg_name_ok(".hidden"));
    TEST_ASSERT_TRUE(pkg_version_ok("1:2.0~rc1-3+b1"));
    TEST_ASSERT_FALSE(pkg_version_ok("v1"));
    TEST_ASSERT_FALSE(pkg_version_ok("1/2"));
    TEST_ASSERT_FALSE(pkg_version_ok(""));
}

static pkg_list_t list_of(const char *text)
{
    pkg_list_t  l   = { 0 };
    const char *why = "";

    TEST_ASSERT_TRUE_MESSAGE(pkg_parse(&l, strdup(text), NULL, &why), why);
    return l;
}

static void test_control(void)
{
    pkg_list_t l = list_of("Package: one\nVersion: 1-1\nArchitecture: all\nX-New: what is this\nDescription: first\n second\n .\n third\n"
                           "\nPackage: two\nVersion: 2\nArchitecture: esp32s31\nDepends: one (>= 1)\nSize: 123\n");
    TEST_ASSERT_EQUAL(2, l.n);
    TEST_ASSERT_EQUAL_STRING("one", l.v[0].name);
    TEST_ASSERT_EQUAL_STRING("first", l.v[0].summary);
    TEST_ASSERT_EQUAL_STRING(" second\n .\n third", l.v[0].more);
    TEST_ASSERT_EQUAL_STRING("one (>= 1)", l.v[1].depends);
    TEST_ASSERT_EQUAL(123, l.v[1].size);
    pkg_list_free(&l);

    static const char *const bad[] = {
        "Version: 1\nArchitecture: all\n", "Package: ../x\nVersion: 1\nArchitecture: all\n", "Package: one\nArchitecture: all\n",
        "Package: one\nVersion: rm -rf\nArchitecture: all\n", "no colon here\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        pkg_list_t  b   = { 0 };
        const char *why = NULL;
        TEST_ASSERT_FALSE_MESSAGE(pkg_parse(&b, strdup(bad[i]), NULL, &why), bad[i]);
        TEST_ASSERT_NOT_NULL(why);
        pkg_list_free(&b);
    }
}

/* The names in the order they would go in, or what is wrong. */
static void plan(const char *have, const char *from, const char *what, const char *is)
{
    pkg_list_t   h = list_of(have), f = list_of(from);
    const pkg_t *order[16], *const want = pkg_newest(&f, what, CHIP);
    char         err[160] = "", got[200] = "";

    TEST_ASSERT_NOT_NULL_MESSAGE(want, what);
    const int n = pkg_plan(&h, &f, CHIP, &want, 1, order, 16, err, sizeof(err));
    for (int i = 0; i < n; i++) {
        snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%s %s", (i > 0) ? ", " : "", order[i]->name, order[i]->version);
    }
    TEST_ASSERT_EQUAL_STRING(is, (n < 0) ? err : got);
    pkg_list_free(&h);
    pkg_list_free(&f);
}

#define P(name, version, more) "Package: " name "\nVersion: " version "\nArchitecture: " CHIP "\n" more "\n"

static void test_plans(void)
{
    static const char board[] = P("espix", "0.7.0", "Provides: espix-abi-5, psram-mb (= 16), mmu\n");
    static const char shelf[] =
        P("app", "1-1", "") P("app", "2-1", "Depends: lib (>= 2), sh\n") P("lib", "1-1", "") P("lib", "2-1", "Depends: espix-abi-5\n")
        P("busybox", "1-1", "Provides: sh\n") P("big", "1-1", "Depends: psram-mb (>= 32)\n") P("small", "1-1", "Depends: psram-mb (>= 8) | nosuch\n")
        P("ring-a", "1-1", "Depends: ring-b\n") P("ring-b", "1-1", "Depends: ring-a\n") P("foe", "1-1", "Conflicts: lib\n")
        "Package: other\nVersion: 1-1\nArchitecture: esp32s3\n\n";

    plan(board, shelf, "app", "lib 2-1, busybox 1-1, app 2-1");
    plan(board, shelf, "small", "small 1-1");
    plan(board, shelf, "big", "big needs psram-mb (>= 32), which is not to be had");
    plan(board, shelf, "ring-a", "ring-b 1-1, ring-a 1-1");

    char have[512];
    snprintf(have, sizeof(have), "%s%s", board, P("lib", "1-1", ""));
    plan(have, shelf, "app", "lib 2-1, busybox 1-1, app 2-1");
    plan(have, shelf, "foe", "foe and lib cannot be installed together");
    snprintf(have, sizeof(have), "%s%s%s", board, P("lib", "1-1", ""), P("old", "1-1", "Depends: lib (<< 2)\n"));
    plan(have, shelf, "app", "old needs lib (<< 2), which is not to be had");

    pkg_list_t f = list_of(shelf), h = list_of(have);
    TEST_ASSERT_NULL(pkg_newest(&f, "other", CHIP));
    char  err[160];
    char *lib[] = { "lib", "old" };
    TEST_ASSERT_FALSE(pkg_can_go(&h, lib, 1, err, sizeof(err)));
    TEST_ASSERT_TRUE(pkg_can_go(&h, lib, 2, err, sizeof(err)));
    pkg_list_free(&f);
    pkg_list_free(&h);
}

void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_versions);
    RUN_TEST(test_names);
    RUN_TEST(test_control);
    RUN_TEST(test_plans);
    exit(UNITY_END());
}
