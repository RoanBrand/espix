#include "unity.h"

#include "espix_sigset.h"

static void test_sigbit_range(void)
{
    TEST_ASSERT_EQUAL_HEX64(0, espix_sigbit(0));
    TEST_ASSERT_EQUAL_HEX64(0, espix_sigbit(-1));
    TEST_ASSERT_EQUAL_HEX64(0, espix_sigbit(NSIG));
    TEST_ASSERT_EQUAL_HEX64(1, espix_sigbit(SIGHUP));
    TEST_ASSERT_EQUAL_HEX64(0x40000000u, espix_sigbit(31));
}

static void test_stopping_is_never_caught(void)
{
    TEST_ASSERT_EQUAL_HEX64(ESPIX_SIG_STOPPING, ESPIX_SIG_STOPPING & ESPIX_SIG_UNCATCHABLE);
}

static void test_uncatchable(void)
{
    TEST_ASSERT_EQUAL_HEX64(espix_sigbit(SIGKILL) | espix_sigbit(SIGSTOP), ESPIX_SIG_UNCATCHABLE);
    TEST_ASSERT_EQUAL_HEX64(0, ESPIX_SIG_UNCATCHABLE & espix_sigbit(SIGTERM));
}

static void test_ticks_saturate_below_forever(void)
{
    TEST_ASSERT_EQUAL_UINT32(250, espix_ticks_from_us(1000000, 250, UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(0, espix_ticks_from_us(0, 250, UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(1, espix_ticks_from_us(3999, 250, UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(2, espix_ticks_from_us(4001, 250, UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX - 1,
                             espix_ticks_from_us(UINT64_MAX / 1000, 250,
                                                 UINT32_MAX));
}

void run_sigset_tests(void)
{
    RUN_TEST(test_sigbit_range);
    RUN_TEST(test_stopping_is_never_caught);
    RUN_TEST(test_uncatchable);
    RUN_TEST(test_ticks_saturate_below_forever);
}
