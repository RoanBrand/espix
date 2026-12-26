/*
 * POSIX threads for U-mode apps. A thread is the kernel's, made by clone(); the
 * rest is built here on its futexes, as musl builds it on Linux's: joins, keys
 * and the locks picolibc's stdio and malloc take. The locks apps use are in sync.c.
 */
#include <errno.h>
#include <limits.h>
#include "tls.h"
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/lock.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "sync.h"

/* LR/SC, never an AMO: a U-mode AMO can lose an update against the other core (docs/KNOWN-ISSUES.md). */
static inline uint32_t xchg(volatile void *p, uint32_t v)
{
    uint32_t old, fail;
    __asm__ volatile ("1: lr.w.aqrl %0, (%2)\n"
                      "   sc.w.rl   %1, %3, (%2)\n"
                      "   bnez      %1, 1b"
                      : "=&r"(old), "=&r"(fail) : "r"(p), "r"(v) : "memory");
    return old;
}

static inline int fetch_add(volatile void *p, int d)
{
    int old, sum, fail;
    __asm__ volatile ("1: lr.w.aqrl %0, (%3)\n"
                      "   add       %1, %0, %4\n"
                      "   sc.w.rl   %2, %1, (%3)\n"
                      "   bnez      %2, 1b"
                      : "=&r"(old), "=&r"(sum), "=&r"(fail) : "r"(p), "r"(d) : "memory");
    return old;
}

#define KEYS_MAX  32
#define DTOR_ROUNDS 4

enum { JOINABLE, DETACHED, EXITING };

/* A thread: its join word, result and keys, its TLS block after it. */
struct thread {
    volatile int    tid;    /* nonzero while it runs; the kernel zeroes it and wakes joiners at the end */
    int             state;
    void         *(*fn)(void *);
    void           *arg;
    void           *ret;
    void           *keys[KEYS_MAX];
    void           *map;    /* its stack's mapping, or NULL for one the app gave it */
    size_t          maplen;
    struct thread  *next;   /* a detached thread that has ended, until the kernel lets go of it */
};

static struct thread s_main;
static __thread struct thread *t_self;
static int s_live = 1;              /* threads running, the main one included */
static struct thread *s_ended;

static struct thread *self(void)
{
    struct thread *const t = t_self;
    return (t != NULL) ? t : &s_main;
}

/* The main thread's is asked for once, and again in a fork's child. */
int __espix_tid(void)
{
    struct thread *const t = self();
    if (t->tid == 0) {
        t->tid = gettid();
    }
    return t->tid;
}

/* ------------------------------------------------------------------ libc's own locks */

/* 0 free, 1 held, 2 held with waiters: Drepper's "Futexes Are Tricky", mutex 2. */
static void word_lock(volatile int *w)
{
    int c = 0;
    if (__atomic_compare_exchange_n(w, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    if (c != 2) {
        c = (int)xchg(w, 2);
    }
    while (c != 0) {
        futex_wait(w, ESPIX_FUTEX_WAIT, 2, NULL);
        c = (int)xchg(w, 2);
    }
}

static void word_unlock(volatile int *w)
{
    if (xchg(w, 0) == 2) {
        futex_wake(w, 1);
    }
}

/* ------------------------------------------------------------------ picolibc's locks */

struct __lock {
    volatile int   word;
    struct thread *owner;
    int            count;
};

struct __lock __lock___libc_recursive_mutex;

void __retarget_lock_init(_LOCK_T *l)           { *l = calloc(1, sizeof(struct __lock)); }
void __retarget_lock_init_recursive(_LOCK_T *l) { *l = calloc(1, sizeof(struct __lock)); }
void __retarget_lock_close(_LOCK_T l)           { if (l != &__lock___libc_recursive_mutex) free(l); }
void __retarget_lock_close_recursive(_LOCK_T l) { if (l != &__lock___libc_recursive_mutex) free(l); }

void __retarget_lock_acquire(_LOCK_T l)
{
    if (l != NULL) {
        word_lock(&l->word);
    }
}

void __retarget_lock_release(_LOCK_T l)
{
    if (l != NULL) {
        word_unlock(&l->word);
    }
}

static void lock_recursive(struct __lock *l)
{
    struct thread *const me = self();
    if (l->owner == me) {
        l->count++;
        return;
    }
    word_lock(&l->word);
    l->owner = me;
    l->count = 1;
}

static void unlock_recursive(struct __lock *l)
{
    if (--l->count == 0) {
        l->owner = NULL;
        word_unlock(&l->word);
    }
}

void __retarget_lock_acquire_recursive(_LOCK_T l)
{
    if (l != NULL) {
        lock_recursive(l);
    }
}

void __retarget_lock_release_recursive(_LOCK_T l)
{
    if (l != NULL) {
        unlock_recursive(l);
    }
}

/* ------------------------------------------------------------------ threads */

/* Detached threads that ended, freed once the kernel has zeroed their tid. */
static void reap_ended(void)
{
    struct thread *t = (struct thread *)(uintptr_t)xchg(&s_ended, 0);
    while (t != NULL) {
        struct thread *const next = t->next;
        if (t->tid == 0) {
            free(t);
        } else {
            t->next = __atomic_load_n(&s_ended, __ATOMIC_ACQUIRE);
            while (!__atomic_compare_exchange_n(&s_ended, &t->next, t, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            }
        }
        t = next;
    }
}

/* The first of a new thread, on its own stack (clone.S); its tid is set by then. */
static int thread_start(void *arg)
{
    struct thread *const t = arg;
    t_self = t;
    pthread_exit(t->fn(t->arg));
}

int __espix_clone(int (*fn)(void *), void *stack, int flags, void *arg, volatile int *ptid, void *tls,
                  volatile int *ctid);

#define CLONE_PTHREAD (ESPIX_CLONE_VM | ESPIX_CLONE_FS | ESPIX_CLONE_FILES | ESPIX_CLONE_SIGHAND | \
                       ESPIX_CLONE_THREAD | ESPIX_CLONE_SYSVSEM | ESPIX_CLONE_SETTLS | \
                       ESPIX_CLONE_PARENT_SETTID | ESPIX_CLONE_CHILD_CLEARTID)

/* glibc's size, for address space alone: a page is mapped when it is touched. A smaller one asked for is this at least. */
#define STACK_DEFAULT (8u * 1024 * 1024)
#define STACK_FLOOR   (1024u * 1024)
#define STACK_GUARD   4096u

static bool stack_map(struct thread *t, size_t asked)
{
    size_t n = (asked == 0) ? STACK_DEFAULT : (asked < STACK_FLOOR) ? STACK_FLOOR : asked;
    n = ((n + 4095) & ~(size_t)4095) + STACK_GUARD;
    void *const m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        return false;
    }
    (void)mprotect(m, STACK_GUARD, PROT_NONE);
    t->map    = m;
    t->maplen = n;
    return true;
}

int pthread_create(pthread_t *out, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    reap_ended();
    const size_t align = (_tls_align() > 16) ? _tls_align() : 16;
    struct thread *const t = calloc(1, sizeof(*t) + align + _tls_size());
    if (t == NULL) {
        return EAGAIN;
    }
    void *const tls = (void *)(((uintptr_t)(t + 1) + align - 1) & ~(uintptr_t)(align - 1));
    _init_tls(tls);
    t->fn    = fn;
    t->arg   = arg;
    t->state = (attr != NULL && attr->detachstate == PTHREAD_CREATE_DETACHED) ? DETACHED : JOINABLE;
    uintptr_t top;
    if (attr != NULL && attr->stackaddr != NULL) {
        top = (uintptr_t)attr->stackaddr + (size_t)attr->stacksize;
    } else if (stack_map(t, (attr != NULL) ? (size_t)attr->stacksize : 0)) {
        top = (uintptr_t)t->map + t->maplen;
    } else {
        free(t);
        return EAGAIN;
    }

    (void)fetch_add(&s_live, 1);
    const int r = __espix_clone(thread_start, (void *)(top & ~(uintptr_t)15), CLONE_PTHREAD, t, &t->tid, tls, &t->tid);
    if (r < 0) {
        (void)fetch_add(&s_live, -1);
        if (t->map != NULL) {
            munmap(t->map, t->maplen);
        }
        free(t);
        return -r;
    }
    *out = (pthread_t)(uintptr_t)t;
    return 0;
}

/* The end of a thread nobody joins: its stack goes first, so what follows runs on none, signals blocked. */
static void __attribute__((noreturn)) unmap_and_exit(void *map, size_t len)
{
    const uint64_t all = ~0ull;
    (void)espix_sys4(ESPIX_SYS_RT_SIGPROCMASK, SIG_SETMASK, &all, NULL, sizeof(all));
    register long a0 __asm__("a0") = (long)map;
    register long a1 __asm__("a1") = (long)len;
    __asm__ volatile ("li a7, %2\n\tecall\n\tli a0, 0\n\tli a7, %3\n\tecall"
                      : : "r"(a0), "r"(a1), "i"(ESPIX_SYS_MUNMAP), "i"(ESPIX_SYS_EXIT) : "a7", "memory");
    __builtin_unreachable();
}

static void run_destructors(struct thread *t);

void pthread_exit(void *ret)
{
    struct thread *const t = self();
    t->ret = ret;
    run_destructors(t);
    /* The last thread out ends the process as exit(0) would, atexit handlers and all. */
    if (fetch_add(&s_live, -1) == 1) {
        exit(0);
    }
    if (t != &s_main &&
        xchg(&t->state, EXITING) == DETACHED) {
        void *const map = t->map;
        const size_t len = t->maplen;
        t->next = __atomic_load_n(&s_ended, __ATOMIC_ACQUIRE);
        while (!__atomic_compare_exchange_n(&s_ended, &t->next, t, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
        if (map != NULL) {
            unmap_and_exit(map, len);
        }
    }
    espix_sys1(ESPIX_SYS_EXIT, 0);
    for (;;) {
    }
}

/* A thread that has ended, its stack and all. */
static void thread_free(struct thread *t)
{
    if (t->map != NULL) {
        munmap(t->map, t->maplen);
    }
    free(t);
}

static void join_wait(struct thread *t)
{
    for (int tid; (tid = t->tid) != 0;) {
        futex_wait(&t->tid, ESPIX_FUTEX_WAIT, tid, NULL);
    }
}

int pthread_join(pthread_t th, void **ret)
{
    struct thread *const t = (struct thread *)(uintptr_t)th;
    if (t == self()) {
        return EDEADLK;
    }
    if (t == &s_main || t->state == DETACHED) {
        return EINVAL;
    }
    join_wait(t);
    if (ret != NULL) {
        *ret = t->ret;
    }
    thread_free(t);
    return 0;
}

int pthread_detach(pthread_t th)
{
    struct thread *const t = (struct thread *)(uintptr_t)th;
    if (t == &s_main) {
        return EINVAL;
    }
    /* Already on its way out as a joinable thread: join it here instead. */
    if (xchg(&t->state, DETACHED) == EXITING) {
        join_wait(t);
        thread_free(t);
    }
    return 0;
}

pthread_t pthread_self(void)              { return (pthread_t)(uintptr_t)self(); }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }
int sched_yield(void)                      { return (int)espix_sys0(ESPIX_SYS_SCHED_YIELD); }
void pthread_yield(void)                   { sched_yield(); }

int sched_getcpu(void)
{
    unsigned cpu = 0;
    return (espix_ret(espix_sys2(ESPIX_SYS_GETCPU, &cpu, NULL)) < 0) ? -1 : (int)cpu;
}

static pid_t tid_of(const struct thread *t)
{
    return (t == &s_main) ? getpid() : t->tid;
}

/* A thread that has ended and waits to be joined takes it and does nothing, as on Linux. */
int pthread_kill(pthread_t t, int sig)
{
    const pid_t tid = tid_of((const struct thread *)t);
    return (tid != 0) ? (int)-espix_sys2(ESPIX_SYS_TKILL, tid, sig) : (sig < 0 || sig >= NSIG) ? EINVAL : 0;
}

int pthread_setschedparam(pthread_t t, int policy, const struct sched_param *p)
{
    const struct thread *const th = (const struct thread *)(uintptr_t)t;
    if (th == NULL || p == NULL) {
        return EINVAL;
    }
    return (int)-espix_sys3(ESPIX_SYS_SCHED_SETSCHEDULER, tid_of(th), policy, &p->sched_priority);
}

int pthread_getschedparam(pthread_t t, int *policy, struct sched_param *p)
{
    const struct thread *const th = (const struct thread *)(uintptr_t)t;
    if (th == NULL || p == NULL) {
        return EINVAL;
    }
    const long how = espix_sys1(ESPIX_SYS_SCHED_GETSCHEDULER, tid_of(th));
    const long r = (how < 0) ? how : espix_sys2(ESPIX_SYS_SCHED_GETPARAM, tid_of(th), &p->sched_priority);
    if (r < 0) {
        return (int)-r;
    }
    if (policy != NULL) {
        *policy = (int)how;
    }
    return 0;
}

int sched_get_priority_min(int policy)      { return (int)espix_ret(espix_sys1(ESPIX_SYS_SCHED_GET_PRIORITY_MIN, policy)); }
int sched_get_priority_max(int policy)      { return (int)espix_ret(espix_sys1(ESPIX_SYS_SCHED_GET_PRIORITY_MAX, policy)); }
int pthread_setconcurrency(int level)      { (void)level; return 0; }
int pthread_getconcurrency(void)           { return 0; }

#define ATFORK_MAX 16

static struct {
    void (*prepare)(void), (*parent)(void), (*child)(void);
} s_atfork[ATFORK_MAX];
static int s_natfork;

int pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void))
{
    lock_recursive(&__lock___libc_recursive_mutex);
    const bool room = s_natfork < ATFORK_MAX;
    if (room) {
        s_atfork[s_natfork].prepare = prepare;
        s_atfork[s_natfork].parent  = parent;
        s_atfork[s_natfork].child   = child;
        s_natfork++;
    }
    unlock_recursive(&__lock___libc_recursive_mutex);
    return room ? 0 : ENOMEM;
}

/* Around fork(): the handlers, last registered first to prepare, and libc's lock held across it. */
void __espix_fork_prepare(void)
{
    for (int i = s_natfork - 1; i >= 0; i--) {
        if (s_atfork[i].prepare != NULL) {
            s_atfork[i].prepare();
        }
    }
    lock_recursive(&__lock___libc_recursive_mutex);
}

void __espix_fork_parent(void)
{
    unlock_recursive(&__lock___libc_recursive_mutex);
    for (int i = 0; i < s_natfork; i++) {
        if (s_atfork[i].parent != NULL) {
            s_atfork[i].parent();
        }
    }
}

/* The child has the calling thread alone, under another id. */
void __espix_fork_child(void)
{
    self()->tid = 0;
    s_live = 1;
    unlock_recursive(&__lock___libc_recursive_mutex);
    for (int i = 0; i < s_natfork; i++) {
        if (s_atfork[i].child != NULL) {
            s_atfork[i].child();
        }
    }
}

int pthread_setname_np(pthread_t th, const char *name) { (void)th; (void)name; return 0; }

int pthread_getname_np(pthread_t th, char *buf, size_t len)
{
    (void)th;
    if (len > 0) {
        buf[0] = '\0';
    }
    return 0;
}

/* ------------------------------------------------------------------ attributes */

int pthread_attr_init(pthread_attr_t *a)
{
    *a = (pthread_attr_t){ .is_initialized = 1, .detachstate = PTHREAD_CREATE_JOINABLE };
    return 0;
}

int pthread_attr_destroy(pthread_attr_t *a) { a->is_initialized = 0; return 0; }

int pthread_attr_setdetachstate(pthread_attr_t *a, int s)
{
    if (s != PTHREAD_CREATE_JOINABLE && s != PTHREAD_CREATE_DETACHED) {
        return EINVAL;
    }
    a->detachstate = s;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *a, int *s) { *s = a->detachstate; return 0; }

int pthread_attr_setstacksize(pthread_attr_t *a, size_t n)
{
    a->stacksize = (int)n;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *n) { *n = (size_t)a->stacksize; return 0; }

int pthread_attr_setstack(pthread_attr_t *a, void *addr, size_t n)
{
    a->stackaddr = addr;
    a->stacksize = (int)n;
    return 0;
}

int pthread_attr_getstack(const pthread_attr_t *a, void **addr, size_t *n)
{
    *addr = a->stackaddr;
    *n    = (size_t)a->stacksize;
    return 0;
}

int pthread_attr_setguardsize(pthread_attr_t *a, size_t n)        { (void)a; (void)n; return 0; }
int pthread_attr_getguardsize(const pthread_attr_t *a, size_t *n) { (void)a; *n = 4096; return 0; }

/* ------------------------------------------------------------------ once and keys */

int pthread_once(pthread_once_t *o, void (*fn)(void))
{
    volatile int *const st = &o->init_executed;     /* 0 not run, 1 running, 2 done */
    int c = 0;
    if (__atomic_compare_exchange_n(st, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
        fn();
        __atomic_store_n(st, 2, __ATOMIC_RELEASE);
        futex_wake(st, INT_MAX);
        return 0;
    }
    while ((c = __atomic_load_n(st, __ATOMIC_ACQUIRE)) != 2) {
        futex_wait(st, ESPIX_FUTEX_WAIT, c, NULL);
    }
    return 0;
}

static struct __lock s_keys_lock;
static bool          s_key_used[KEYS_MAX];
static void        (*s_key_dtor[KEYS_MAX])(void *);

int pthread_key_create(pthread_key_t *k, void (*dtor)(void *))
{
    int r = EAGAIN;
    lock_recursive(&s_keys_lock);
    for (int i = 0; i < KEYS_MAX; i++) {
        if (!s_key_used[i]) {
            s_key_used[i] = true;
            s_key_dtor[i] = dtor;
            *k = (pthread_key_t)i;
            r  = 0;
            break;
        }
    }
    unlock_recursive(&s_keys_lock);
    return r;
}

int pthread_key_delete(pthread_key_t k)
{
    if (k >= KEYS_MAX) {
        return EINVAL;
    }
    lock_recursive(&s_keys_lock);
    s_key_used[k] = false;
    s_key_dtor[k] = NULL;
    unlock_recursive(&s_keys_lock);
    return 0;
}

int pthread_setspecific(pthread_key_t k, const void *v)
{
    if (k >= KEYS_MAX || !s_key_used[k]) {
        return EINVAL;
    }
    self()->keys[k] = (void *)v;
    return 0;
}

void *pthread_getspecific(pthread_key_t k)
{
    return (k < KEYS_MAX) ? self()->keys[k] : NULL;
}

static void run_destructors(struct thread *t)
{
    for (int round = 0; round < DTOR_ROUNDS; round++) {
        bool any = false;
        for (int i = 0; i < KEYS_MAX; i++) {
            void *const v = t->keys[i];
            void (*const dtor)(void *) = s_key_dtor[i];
            if (v != NULL && dtor != NULL) {
                t->keys[i] = NULL;
                dtor(v);
                any = true;
            }
        }
        if (!any) {
            break;
        }
    }
}
