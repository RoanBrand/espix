/*
 * What this chip needs of the compiler's built-ins, included ahead of every S31 source by espix-cc.
 *
 * Atomics are LR/SC here, never AMOs, and GCC 15 loses the value of such an exchange when it has to retry: a
 * compare-and-swap does it instead. And fence.i does not empty the instruction cache, which the kernel can.
 */
#pragma once

#ifndef __ASSEMBLER__

#define __atomic_exchange(p, v, r, o) __extension__({ \
    __typeof__(p) espix_p_ = (p); __typeof__(r) espix_r_ = (r); __typeof__(*(v)) espix_v_ = *(v); \
    __atomic_load(espix_p_, espix_r_, __ATOMIC_RELAXED); \
    while (!__atomic_compare_exchange(espix_p_, espix_r_, &espix_v_, 1, (o), __ATOMIC_RELAXED)) { } })

#define __atomic_exchange_n(p, v, o) __extension__({ \
    __typeof__(p) espix_np_ = (p); __typeof__(__atomic_load_n(espix_np_, 0)) espix_nv_ = (v), espix_nr_ = __atomic_load_n(espix_np_, __ATOMIC_RELAXED); \
    while (!__atomic_compare_exchange_n(espix_np_, &espix_nr_, espix_nv_, 1, (o), __ATOMIC_RELAXED)) { } \
    espix_nr_; })

#define __sync_lock_test_and_set(p, ...) __atomic_exchange_n((p), __VA_ARGS__, __ATOMIC_ACQUIRE)

#define __builtin___clear_cache(b, e) __extension__({ \
    void espix_clear_cache(void *, void *) __asm__("__clear_cache"); espix_clear_cache((void *)(b), (void *)(e)); })

#endif
