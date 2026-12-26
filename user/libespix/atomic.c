/*
 * The atomics the compiler makes calls of.
 *
 * On the S3 that is all of them: an app's memory is PSRAM, where the chip's compare-and-swap does not hold against the
 * other core, and the compiler is told not to use it (tools/espix-cc). They are the kernel's compare-and-swap and what
 * follows from it. A store is one of them: a plain one that came between the read and the write of another's change
 * would be lost.
 *
 * On the S31 it is those of 64 bits, which the chip has no instruction for: under a lock, as Linux's libatomic has them,
 * and so between the threads of one process only.
 */
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>

#pragma GCC diagnostic ignored "-Wbuiltin-declaration-mismatch"

/* `old` starts as a guess, and a swap that fails says what was there. */
#define CHANGE(n, type, name, args, to, result)                                                    \
    type name##_##n args                                                                           \
    {                                                                                              \
        type old = *(volatile type *)p;                                                            \
        while (!__atomic_compare_exchange_##n(p, &old, (type)(to), false, 5, 5)) {                 \
        }                                                                                          \
        return (type)(result);                                                                     \
    }

#define OP(n, type, op, expr)                                                                      \
    CHANGE(n, type, __atomic_fetch_##op, (volatile void *p, type v, int order), expr, old)         \
    CHANGE(n, type, __sync_fetch_and_##op, (volatile void *p, type v), expr, old)                  \
    CHANGE(n, type, __sync_##op##_and_fetch, (volatile void *p, type v), expr, expr)

#define ATOMICS(n, type)                                                                           \
    bool __atomic_compare_exchange_##n(volatile void *, void *, type, bool, int, int);             \
    OP(n, type, add, old + v)                                                                      \
    OP(n, type, sub, old - v)                                                                      \
    OP(n, type, and, old & v)                                                                      \
    OP(n, type, or, old | v)                                                                       \
    OP(n, type, xor, old ^ v)                                                                      \
    OP(n, type, nand, ~(old & v))                                                                  \
    CHANGE(n, type, __atomic_exchange, (volatile void *p, type v, int order), v, old)              \
    CHANGE(n, type, __sync_lock_test_and_set, (volatile void *p, type v), v, old)                  \
    type __sync_val_compare_and_swap_##n(volatile void *p, type old, type v)                       \
    {                                                                                              \
        (void)__atomic_compare_exchange_##n(p, &old, v, false, 5, 5);                              \
        return old;                                                                                \
    }                                                                                              \
    bool __sync_bool_compare_and_swap_##n(volatile void *p, type old, type v)                      \
    {                                                                                              \
        return __atomic_compare_exchange_##n(p, &old, v, false, 5, 5);                             \
    }                                                                                              \
    void __atomic_store_##n(volatile void *p, type v, int order)                                   \
    {                                                                                              \
        (void)__atomic_exchange_##n(p, v, order);                                                  \
    }

#define LOAD(n, type)                                                                              \
    type __atomic_load_##n(const volatile void *p, int order)                                      \
    {                                                                                              \
        const type v = *(const volatile type *)p;                                                  \
        __asm__ volatile ("memw" : : : "memory");                                                  \
        return v;                                                                                  \
    }

#if ESPIX_NOMMU_APP

ATOMICS(1, uint8_t)
ATOMICS(2, uint16_t)
ATOMICS(4, uint32_t)

LOAD(1, uint8_t)
LOAD(2, uint16_t)
LOAD(4, uint32_t)

bool __atomic_test_and_set(volatile void *p, int order)
{
    return __atomic_exchange_1(p, 1, order) != 0;
}

#else

bool __atomic_compare_exchange_8(volatile void *p, void *expected, uint64_t v, bool weak, int yes, int no)
{
    static uint32_t s_locks[16];
    uint32_t *const lock = &s_locks[((uintptr_t)p >> 3) % 16];
    uint32_t free = 0;
    while (!__atomic_compare_exchange_n(lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        free = 0;
        sched_yield();
    }
    const uint64_t now = *(volatile uint64_t *)p;
    const bool     is  = now == *(uint64_t *)expected;
    if (is) {
        *(volatile uint64_t *)p = v;
    } else {
        *(uint64_t *)expected = now;
    }
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
    return is;
}

#endif

ATOMICS(8, uint64_t)
/* Two words, which one access does not read. */
CHANGE(8, uint64_t, __atomic_load, (volatile void *p, int order), old, old)

void __sync_lock_release_8(volatile void *p)
{
    (void)__atomic_exchange_8(p, 0, 5);
}
