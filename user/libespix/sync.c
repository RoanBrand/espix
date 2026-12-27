/*
 * Mutexes, condition variables, read-write locks, barriers, spinlocks and semaphores, for threads and for processes.
 *
 * Each is one word that holds all of its state (a semaphore, two), so it works wherever its memory is: in one
 * process, or in what a mapping shares between several. Who has to wait sleeps on the word, on the kernel's futexes,
 * which know shared memory by the memory itself. Nothing is allocated, and a word of zeros is a free lock, as on Linux.
 *
 * Every change is a compare-and-swap: a U-mode AMO can lose an update to the other core (docs/USER-MODE.md).
 */
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#include "sync.h"

typedef volatile uint32_t word_t;

/* The static initializers' value, which no lock in use has. */
#define UNSET 0xFFFFFFFFu

/* False when it was no longer `*was`, which then is what it was. */
static inline __attribute__((always_inline)) bool swap(word_t *w, uint32_t *was, uint32_t to)
{
    return __atomic_compare_exchange_n(w, was, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static uint32_t read_word(word_t *w)
{
    uint32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    return (v == UNSET && swap(w, &v, 0)) ? 0 : v;
}

/* Sleep while *w is v, until abs on clk or for ever: 0 for any reason to look again, else ETIMEDOUT or ESRCH. */
static int sleep_on(word_t *w, int op, uint32_t v, clockid_t clk, const struct timespec *abs)
{
    struct timespec rel;
    if (abs != NULL && !until(clk, abs, &rel)) {
        return ETIMEDOUT;
    }
    const int r = futex_wait((volatile int *)w, op, (int)v, (abs != NULL) ? &rel : NULL);
    return (r == -ETIMEDOUT || r == -ESRCH) ? -r : 0;
}

static void wake(word_t *w, int n)
{
    futex_wake((volatile int *)w, n);
}

static bool bad_time(const struct timespec *abs)
{
    return abs != NULL && (abs->tv_nsec < 0 || abs->tv_nsec >= 1000000000);
}

/* ------------------------------------------------------------------ mutexes */

/*
 * | owner's tid, 0 for free: 20 | held again by it: 8 | robust | kind: 2 | sleepers |
 *
 * A plain mutex does not say who owns it, only that it is owned. A robust one whose owner has died goes to the next
 * to ask with EOWNERDEAD and the mark LEFT, and if that leaves it with the mark, it is lost for good.
 */
#define SLEEPERS 1u
#define KIND(v)  (((v) >> 1) & 3)
#define KIND_AT  1
#define ROBUST   8u
#define TYPE     (ROBUST | 3u << KIND_AT)       /* what stays while nobody has it */
#define AGAIN    0x10u
#define AGAINS   0xFF0u
#define LEFT     0x800u                         /* the count's highest bit, which a robust mutex does without */
#define OWNER    0xFFFFF000u
#define LOST     OWNER                          /* as the owner: ENOTRECOVERABLE */
_Static_assert(ESPIX_FUTEX_OWNER_SHIFT == 12, "the owner is where ESPIX_FUTEX_WAIT_OWNER looks for it");

int pthread_mutexattr_init(pthread_mutexattr_t *a)
{
    *a = (pthread_mutexattr_t){ .is_initialized = 1, .type = PTHREAD_MUTEX_DEFAULT };
    return 0;
}

int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { a->is_initialized = 0; return 0; }

int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type)
{
    if (type < PTHREAD_MUTEX_NORMAL || type > PTHREAD_MUTEX_DEFAULT) {
        return EINVAL;
    }
    a->type      = type;
    a->recursive = (type == PTHREAD_MUTEX_RECURSIVE);
    return 0;
}

int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type) { *type = a->type; return 0; }

/* Bits beside is_initialized's own, for every attribute object: picolibc's have no field for them. */
enum { SHARED = 2, STALWART = 4 };

static int attr_set(int *flags, int bit, int on)
{
    if (on != 0 && on != 1) {
        return EINVAL;
    }
    *flags = on ? *flags | bit : *flags & ~bit;
    return 0;
}

static int attr_get(int flags, int bit, int *on)
{
    *on = (flags & bit) != 0;
    return 0;
}

/* Every lock may be shared; the attribute is only remembered. */
int pthread_mutexattr_setpshared(pthread_mutexattr_t *a, int v)               { return attr_set(&a->is_initialized, SHARED, v); }
int pthread_mutexattr_getpshared(const pthread_mutexattr_t *a, int *v)       { return attr_get(a->is_initialized, SHARED, v); }
int pthread_condattr_setpshared(pthread_condattr_t *a, int v)                { return attr_set(&a->is_initialized, SHARED, v); }
int pthread_condattr_getpshared(const pthread_condattr_t *a, int *v)         { return attr_get(a->is_initialized, SHARED, v); }
int pthread_rwlockattr_setpshared(pthread_rwlockattr_t *a, int v)            { return attr_set(&a->is_initialized, SHARED, v); }
int pthread_rwlockattr_getpshared(const pthread_rwlockattr_t *a, int *v)     { return attr_get(a->is_initialized, SHARED, v); }
int pthread_barrierattr_setpshared(pthread_barrierattr_t *a, int v)          { return attr_set(&a->is_initialized, SHARED, v); }
int pthread_barrierattr_getpshared(const pthread_barrierattr_t *a, int *v)   { return attr_get(a->is_initialized, SHARED, v); }

int pthread_mutexattr_setrobust(pthread_mutexattr_t *a, int v)               { return attr_set(&a->is_initialized, STALWART, v); }
int pthread_mutexattr_getrobust(const pthread_mutexattr_t *a, int *v)        { return attr_get(a->is_initialized, STALWART, v); }

int pthread_mutexattr_setprotocol(pthread_mutexattr_t *a, int p)
{
    (void)a;
    return (p == PTHREAD_PRIO_NONE) ? 0 : (p == PTHREAD_PRIO_INHERIT || p == PTHREAD_PRIO_PROTECT) ? ENOTSUP : EINVAL;
}

int pthread_mutexattr_getprotocol(const pthread_mutexattr_t *a, int *p) { (void)a; *p = PTHREAD_PRIO_NONE; return 0; }

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a)
{
    const int kind = (a != NULL && a->type != PTHREAD_MUTEX_DEFAULT) ? a->type : PTHREAD_MUTEX_NORMAL;
    __atomic_store_n(m, (uint32_t)kind << KIND_AT | ((a != NULL && (a->is_initialized & STALWART)) ? ROBUST : 0), __ATOMIC_RELEASE);
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m)
{
    const uint32_t v = __atomic_load_n(m, __ATOMIC_ACQUIRE);
    return (v != UNSET && (v & OWNER) != 0 && !(v & ROBUST)) ? EBUSY : 0;
}

/* The caller, as the owner of a mutex with these bits. */
static uint32_t owner_for(uint32_t v)
{
    return ((v & TYPE) != 0 ? (uint32_t)__espix_tid() : 1u) << ESPIX_FUTEX_OWNER_SHIFT;
}

/* Asked by a wait that takes no time. */
static bool owner_died(word_t *m, uint32_t v)
{
    static const struct timespec none = { 0 };
    return futex_wait((volatile int *)m, ESPIX_FUTEX_WAIT_OWNER, (int)v, &none) == -ESRCH;
}

/* `wait` is false for trylock. `held` is what a condition variable's wait gave up, to be had again. */
static int mutex_lock(word_t *m, bool wait, clockid_t clk, const struct timespec *abs, uint32_t held)
{
    uint32_t       v    = read_word(m);
    const uint32_t mine = owner_for(v);
    uint32_t       more = held;             /* SLEEPERS once this has slept: others may still */
    for (;;) {
        const uint32_t owner = v & OWNER;
        if (owner == 0) {
            if (swap(m, &v, v | mine | more)) {
                return 0;
            }
            continue;
        }
        if (owner == LOST) {
            return ENOTRECOVERABLE;
        }
        if (owner == mine && KIND(v) == PTHREAD_MUTEX_RECURSIVE) {
            const uint32_t most = (v & ROBUST) ? AGAINS & ~LEFT : AGAINS;
            if ((v & most) == most) {
                return EAGAIN;
            }
            if (swap(m, &v, v + AGAIN)) {
                return 0;
            }
            continue;
        }
        if (owner == mine && KIND(v) == PTHREAD_MUTEX_ERRORCHECK) {
            return wait ? EDEADLK : EBUSY;
        }
        if (!wait && !((v & ROBUST) && owner_died(m, v))) {
            return EBUSY;
        }
        if (bad_time(abs)) {
            return EINVAL;
        }
        if (!(v & SLEEPERS) && !swap(m, &v, v | SLEEPERS)) {
            continue;
        }
        v |= SLEEPERS;
        const int r = sleep_on(m, (v & ROBUST) ? ESPIX_FUTEX_WAIT_OWNER : ESPIX_FUTEX_WAIT, v, clk, abs);
        if (r == ESRCH && swap(m, &v, (v & TYPE) | mine | LEFT | SLEEPERS)) {
            return EOWNERDEAD;
        }
        if (r == ETIMEDOUT) {
            return ETIMEDOUT;
        }
        more = held | SLEEPERS;
        v    = __atomic_load_n(m, __ATOMIC_ACQUIRE);
    }
}

/* Let go of it whole, however often it is held; *held is how often. */
static int mutex_give(word_t *m, uint32_t *held)
{
    uint32_t v = read_word(m);
    if ((v & TYPE) != 0 && (v & OWNER) != owner_for(v)) {
        return EPERM;
    }
    const bool lost = (v & ROBUST) && (v & LEFT);
    while (!swap(m, &v, (v & TYPE) | (lost ? LOST : 0))) {
    }
    *held = v & AGAINS & ((v & ROBUST) ? ~LEFT : ~0u);
    if (v & SLEEPERS) {
        wake(m, lost ? INT_MAX : 1);
    }
    return 0;
}

/* What the mutexes most in use hold: a plain one owned with nobody waiting, and a recursive one that is free. */
#define PLAIN_HELD (1u << ESPIX_FUTEX_OWNER_SHIFT)
#define AGAIN_FREE ((uint32_t)PTHREAD_MUTEX_RECURSIVE << KIND_AT)

int pthread_mutex_lock(pthread_mutex_t *m)
{
    uint32_t v = 0;
    if (swap(m, &v, PLAIN_HELD) || (v == AGAIN_FREE && swap(m, &v, v | owner_for(v)))) {
        return 0;
    }
    return mutex_lock(m, true, CLOCK_REALTIME, NULL, 0);
}

int pthread_mutex_trylock(pthread_mutex_t *m) { return mutex_lock(m, false, CLOCK_REALTIME, NULL, 0); }

int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abs)
{
    return mutex_lock(m, true, CLOCK_REALTIME, abs, 0);
}

int pthread_mutex_clocklock(pthread_mutex_t *m, clockid_t clk, const struct timespec *abs)
{
    return mutex_lock(m, true, clk, abs, 0);
}

int pthread_mutex_unlock(pthread_mutex_t *m)
{
    uint32_t v = PLAIN_HELD, held;
    if (swap(m, &v, 0) || (v == (AGAIN_FREE | owner_for(AGAIN_FREE)) && swap(m, &v, AGAIN_FREE))) {
        return 0;
    }
    v = read_word(m);
    const uint32_t count = (v & ROBUST) ? AGAINS & ~LEFT : AGAINS;
    while (KIND(v) == PTHREAD_MUTEX_RECURSIVE && (v & count) != 0 && (v & OWNER) == owner_for(v)) {
        if (swap(m, &v, v - AGAIN)) {
            return 0;
        }
    }
    return mutex_give(m, &held);
}

int pthread_mutex_consistent(pthread_mutex_t *m)
{
    uint32_t v = read_word(m);
    if (!(v & ROBUST) || !(v & LEFT) || (v & OWNER) != owner_for(v)) {
        return EINVAL;
    }
    while (!swap(m, &v, v & ~LEFT)) {
    }
    return 0;
}

/* ------------------------------------------------------------------ condition variables */

/* | how many wake-ups: 30 | the clock is CLOCK_MONOTONIC | somebody may sleep | */
#define SOMEBODY  1u
#define MONOTONIC 2u
#define WAKE_UP   4u

int pthread_condattr_init(pthread_condattr_t *a)
{
    *a = (pthread_condattr_t){ .is_initialized = 1, .clock = CLOCK_REALTIME };
    return 0;
}

int pthread_condattr_destroy(pthread_condattr_t *a) { a->is_initialized = 0; return 0; }

int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t c)
{
    if (c != CLOCK_REALTIME && c != CLOCK_MONOTONIC) {
        return EINVAL;
    }
    a->clock = (clock_t)c;
    return 0;
}

int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *c)
{
    *c = (clockid_t)a->clock;
    return 0;
}

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a)
{
    __atomic_store_n(c, (a != NULL && a->clock == CLOCK_MONOTONIC) ? MONOTONIC : 0, __ATOMIC_RELEASE);
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }

/* On clk, or on the variable's own clock for -1. */
static int cond_wait(pthread_cond_t *c, pthread_mutex_t *m, int clk, const struct timespec *abs)
{
    if (bad_time(abs)) {
        return EINVAL;
    }
    uint32_t v = read_word(c), held;
    while (!(v & SOMEBODY) && !swap(c, &v, v | SOMEBODY)) {
    }
    v |= SOMEBODY;
    int r = mutex_give(m, &held);
    if (r != 0) {
        return r;
    }
    r = sleep_on(c, ESPIX_FUTEX_WAIT, v, (clk >= 0) ? clk : (v & MONOTONIC) ? CLOCK_MONOTONIC : CLOCK_REALTIME, abs);
    const int l = mutex_lock(m, true, CLOCK_REALTIME, NULL, held);
    return (l != 0) ? l : r;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return cond_wait(c, m, -1, NULL); }

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abs)
{
    return cond_wait(c, m, -1, abs);
}

int pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clk, const struct timespec *abs)
{
    return cond_wait(c, m, clk, abs);
}

static int cond_wake(pthread_cond_t *c, int n)
{
    uint32_t v = read_word(c), to;
    do {
        if (!(v & SOMEBODY)) {
            return 0;
        }
        to = v + WAKE_UP;
        to = (to == UNSET) ? to + WAKE_UP : to;
        to = (n == INT_MAX) ? to & ~SOMEBODY : to;
    } while (!swap(c, &v, to));
    wake(c, n);
    return 0;
}

int pthread_cond_signal(pthread_cond_t *c)    { return cond_wake(c, 1); }
int pthread_cond_broadcast(pthread_cond_t *c) { return cond_wake(c, INT_MAX); }

/* ------------------------------------------------------------------ read-write locks */

/* | readers: 30 | a writer has it | somebody may sleep | */
#define WRITER 2u
#define READER 4u

int pthread_rwlockattr_init(pthread_rwlockattr_t *a)    { a->is_initialized = 1; return 0; }
int pthread_rwlockattr_destroy(pthread_rwlockattr_t *a) { a->is_initialized = 0; return 0; }

int pthread_rwlock_init(pthread_rwlock_t *rw, const pthread_rwlockattr_t *a)
{
    (void)a;
    __atomic_store_n(rw, 0, __ATOMIC_RELEASE);
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *rw) { (void)rw; return 0; }

static int rw_take(word_t *rw, bool write, bool wait, clockid_t clk, const struct timespec *abs)
{
    uint32_t v = read_word(rw);
    for (;;) {
        if (!(v & WRITER) && (!write || v < READER)) {
            if (swap(rw, &v, write ? v | WRITER : v + READER)) {
                return 0;
            }
            continue;
        }
        if (!wait) {
            return EBUSY;
        }
        if (bad_time(abs)) {
            return EINVAL;
        }
        if (!(v & SOMEBODY) && !swap(rw, &v, v | SOMEBODY)) {
            continue;
        }
        if (sleep_on(rw, ESPIX_FUTEX_WAIT, v | SOMEBODY, clk, abs) == ETIMEDOUT) {
            return ETIMEDOUT;
        }
        v = __atomic_load_n(rw, __ATOMIC_ACQUIRE);
    }
}

int pthread_rwlock_rdlock(pthread_rwlock_t *rw)    { return rw_take(rw, false, true, CLOCK_REALTIME, NULL); }
int pthread_rwlock_wrlock(pthread_rwlock_t *rw)    { return rw_take(rw, true, true, CLOCK_REALTIME, NULL); }
int pthread_rwlock_tryrdlock(pthread_rwlock_t *rw) { return rw_take(rw, false, false, CLOCK_REALTIME, NULL); }
int pthread_rwlock_trywrlock(pthread_rwlock_t *rw) { return rw_take(rw, true, false, CLOCK_REALTIME, NULL); }

int pthread_rwlock_clockrdlock(pthread_rwlock_t *rw, clockid_t clk, const struct timespec *abs)
{
    return rw_take(rw, false, true, clk, abs);
}

int pthread_rwlock_clockwrlock(pthread_rwlock_t *rw, clockid_t clk, const struct timespec *abs)
{
    return rw_take(rw, true, true, clk, abs);
}

int pthread_rwlock_timedrdlock(pthread_rwlock_t *rw, const struct timespec *abs)
{
    return pthread_rwlock_clockrdlock(rw, CLOCK_REALTIME, abs);
}

int pthread_rwlock_timedwrlock(pthread_rwlock_t *rw, const struct timespec *abs)
{
    return pthread_rwlock_clockwrlock(rw, CLOCK_REALTIME, abs);
}

/* The last to leave wakes them all: one writer gets it, or every reader. */
int pthread_rwlock_unlock(pthread_rwlock_t *rw)
{
    uint32_t v = read_word(rw), to;
    do {
        if (v < WRITER) {
            return EPERM;
        }
        to = (v & WRITER) ? v & ~WRITER : v - READER;
        to = (to < READER) ? 0 : to;
    } while (!swap(rw, &v, to));
    if (to == 0 && (v & SOMEBODY)) {
        wake(rw, INT_MAX);
    }
    return 0;
}

/* ------------------------------------------------------------------ barriers */

/* | which round: 8 | here already: 12 | how many it takes: 12 | */
#define TAKES     0xFFFu
#define HERE      0x1000u
#define HERES     0xFFF000u
#define ROUND     0x1000000u
#define ROUND_OF(v) ((v) / ROUND)

int pthread_barrierattr_init(pthread_barrierattr_t *a)    { a->is_initialized = 1; return 0; }
int pthread_barrierattr_destroy(pthread_barrierattr_t *a) { a->is_initialized = 0; return 0; }

int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *a, unsigned count)
{
    (void)a;
    if (count == 0 || count > TAKES) {
        return (count == 0) ? EINVAL : EAGAIN;
    }
    __atomic_store_n(b, count, __ATOMIC_RELEASE);
    return 0;
}

int pthread_barrier_destroy(pthread_barrier_t *b) { (void)b; return 0; }

int pthread_barrier_wait(pthread_barrier_t *b)
{
    word_t *const w = b;
    uint32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE), to;
    bool last;
    do {
        last = (v & HERES) / HERE + 1 == (v & TAKES);
        to   = last ? (v & ~HERES) + ROUND : v + HERE;
    } while (!swap(w, &v, to));
    if (last) {
        wake(w, INT_MAX);
        return PTHREAD_BARRIER_SERIAL_THREAD;
    }
    for (const uint32_t round = ROUND_OF(v); ROUND_OF(to) == round; to = __atomic_load_n(w, __ATOMIC_ACQUIRE)) {
        (void)sleep_on(w, ESPIX_FUTEX_WAIT, to, CLOCK_REALTIME, NULL);
    }
    return 0;
}

/* ------------------------------------------------------------------ spinlocks */

int pthread_spin_init(pthread_spinlock_t *s, int pshared) { (void)pshared; *s = 0; return 0; }
int pthread_spin_destroy(pthread_spinlock_t *s)           { (void)s; return 0; }

int pthread_spin_trylock(pthread_spinlock_t *s)
{
    uint32_t free = 0;
    return swap(s, &free, 1) ? 0 : EBUSY;
}

int pthread_spin_lock(pthread_spinlock_t *s)
{
    while (pthread_spin_trylock(s) != 0) {
        sched_yield();      /* the holder may be on this core */
    }
    return 0;
}

int pthread_spin_unlock(pthread_spinlock_t *s)
{
    __atomic_store_n(s, 0, __ATOMIC_RELEASE);
    return 0;
}

/* ------------------------------------------------------------------ semaphores */

static int fail(int why)
{
    errno = why;
    return -1;
}

static void count(volatile int *n, int by)
{
    int v = *n;
    while (!__atomic_compare_exchange_n(n, &v, v + by, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
}

int sem_init(sem_t *s, int pshared, unsigned value)
{
    (void)pshared;
    if (value > SEM_VALUE_MAX) {
        return fail(EINVAL);
    }
    s->value   = (int)value;
    s->waiters = 0;
    return 0;
}

int sem_destroy(sem_t *s) { (void)s; return 0; }

int sem_trywait(sem_t *s)
{
    int v = __atomic_load_n(&s->value, __ATOMIC_ACQUIRE);
    while (v > 0) {
        if (__atomic_compare_exchange_n(&s->value, &v, v - 1, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
            return 0;
        }
    }
    return fail(EAGAIN);
}

static int sem_take(sem_t *s, const struct timespec *abs)
{
    for (;;) {
        struct timespec rel;
        if (sem_trywait(s) == 0) {
            return 0;
        }
        if (bad_time(abs) || (abs != NULL && !until(CLOCK_REALTIME, abs, &rel))) {
            return fail(bad_time(abs) ? EINVAL : ETIMEDOUT);
        }
        count(&s->waiters, 1);
        const int r = futex_wait(&s->value, ESPIX_FUTEX_WAIT, 0, (abs != NULL) ? &rel : NULL);
        count(&s->waiters, -1);
        if (r == -EINTR) {
            return fail(EINTR);
        }
    }
}

int sem_wait(sem_t *s)                                  { return sem_take(s, NULL); }
int sem_timedwait(sem_t *s, const struct timespec *abs) { return sem_take(s, abs); }

int sem_post(sem_t *s)
{
    int v = __atomic_load_n(&s->value, __ATOMIC_ACQUIRE);
    do {
        if (v == SEM_VALUE_MAX) {
            return fail(EOVERFLOW);
        }
    } while (!__atomic_compare_exchange_n(&s->value, &v, v + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE));
    if (__atomic_load_n(&s->waiters, __ATOMIC_SEQ_CST) > 0) {
        futex_wake(&s->value, 1);
    }
    return 0;
}

int sem_getvalue(sem_t *s, int *v)
{
    *v = __atomic_load_n(&s->value, __ATOMIC_ACQUIRE);
    return 0;
}
