/* What the locks are made of: the kernel's futexes, and a thread's id (sync.c, pthread.c). */
#pragma once

#include <stdbool.h>
#include <time.h>

#include "sys.h"

/* The caller's thread id, as gettid() has it but without a syscall: pthread.c's, or without an MMU the kernel's. */
#if ESPIX_NOMMU_APP
int __espix_tid(void) __attribute__((visibility("default")));
#else
int __espix_tid(void) __attribute__((visibility("hidden")));
#endif

/* Sleep while *w is val, for `rel` or for ever: 0 or -errno. */
static inline int futex_wait(volatile int *w, int op, int val, const struct timespec *rel)
{
    struct espix_timespec ts = { 0 };
    if (rel != NULL) {
        ts.sec  = rel->tv_sec;
        ts.nsec = (int32_t)rel->tv_nsec;
    }
    return (int)espix_sys6(ESPIX_SYS_FUTEX, (long)w, op, val, rel ? (long)&ts : 0, 0, 0);
}

static inline void futex_wake(volatile int *w, int n)
{
    (void)espix_sys3(ESPIX_SYS_FUTEX, w, ESPIX_FUTEX_WAKE, n);
}

/* What is left until abs on clk; false once it has passed. */
static inline bool until(clockid_t clk, const struct timespec *abs, struct timespec *rel)
{
    struct timespec now;
    if (clock_gettime(clk, &now) != 0) {
        return false;
    }
    rel->tv_sec  = abs->tv_sec - now.tv_sec;
    rel->tv_nsec = abs->tv_nsec - now.tv_nsec;
    if (rel->tv_nsec < 0) {
        rel->tv_nsec += 1000000000L;
        rel->tv_sec--;
    }
    return rel->tv_sec > 0 || (rel->tv_sec == 0 && rel->tv_nsec > 0);
}
