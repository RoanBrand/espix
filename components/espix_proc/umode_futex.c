/*
 * Futexes: wait while a word holds a value, and wake those waiting on it. libespix builds every lock on them
 * (user/libespix/sync.c), as musl does on Linux's.
 *
 * A word is known by its address in its process; in memory that a mapping shares, by the memory itself, so that a
 * thread of one process is woken by another's. Without an MMU an address is the memory.
 *
 * ESPIX_FUTEX_WAIT_OWNER is for a lock that outlives its holder: the word says which thread that is.
 */
#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "espix_posix.h"
#include "espix_proc_priv.h"
#include "espix_task.h"

typedef struct {
    const void *space;          /* whose address it is; NULL for shared memory */
    uint32_t    at;
} place_t;

/* On the waiting thread's kernel stack, in a list while it waits; it is killed only outside that. */
typedef struct waiter {
    struct waiter *next;
    place_t        on;
    TaskHandle_t   task;
    bool           owner;       /* wants to know of an owner's end */
    bool           woken;
} waiter_t;

#define LISTS 16
static waiter_t         *s_waiting[LISTS];
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_mem;

void espix_um_futex_init(void)
{
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem);
}

static bool place_of(espix_um_proc_t *p, uint32_t uaddr, bool private, place_t *out)
{
    *out = (place_t){ .space = (p->as != NULL) ? (const void *)p->as : p, .at = uaddr };
    if (!private && espix_um_shares(p->as, uaddr)) {
        const void *const mem = espix_um_user_pin(p->as, uaddr, PTE_R);
        if (mem == NULL) {
            return false;
        }
        espix_um_user_unpin(p->as);     /* it stays while it is mapped, and a waiter may be woken for nothing */
        *out = (place_t){ .at = (uint32_t)(uintptr_t)mem };
    }
    return true;
}

static waiter_t **list_of(const place_t *w)
{
    return &s_waiting[(w->at / 4) % LISTS];
}

static bool same(const place_t *a, const place_t *b)
{
    return a->at == b->at && a->space == b->space;
}

static void leave(waiter_t *w)
{
    waiter_t **pp = list_of(&w->on);
    while (*pp != NULL && *pp != w) {
        pp = &(*pp)->next;
    }
    if (*pp == w) {
        *pp = w->next;
    }
}

/* With the lock: in no list from here on. */
static void wake(waiter_t **pp)
{
    waiter_t *const w = *pp;
    *pp = w->next;
    __atomic_store_n(&w->woken, true, __ATOMIC_RELEASE);
    xTaskNotifyGiveIndexed(w->task, ESPIX_NOTIFY_SIG_IDX);
}

/*
 * Into a list, and only then is the word read, all under the lock: a waker either changed the word before that, or
 * finds this waiter. The fences are the ordering: IDF's locks are a bare LR/SC with no barrier.
 */
static int32_t enter(espix_um_proc_t *p, uint32_t uaddr, uint32_t val, waiter_t *w)
{
    uint32_t now;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    waiter_t **const list = list_of(&w->on);
    w->next = *list;
    *list   = w;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int32_t r = espix_um_copyin(p->as, &now, uaddr, sizeof(now));
    r = (r != 0) ? r : (now != val) ? -EAGAIN : (w->owner && !espix_proc_tid_lives(val >> ESPIX_FUTEX_OWNER_SHIFT)) ? -ESRCH : 0;
    if (r != 0) {
        leave(w);
    }
    xSemaphoreGive(s_lock);
    return r;
}

/* Out of it again, under the lock, so a waker that found this one has finished with it. Whether one did. */
static bool leave_woken(waiter_t *w)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!w->woken) {
        leave(w);
    }
    xSemaphoreGive(s_lock);
    return w->woken;
}

/*
 * Whether a signal ends the wait. Without an MMU this is where its handler runs, or the process ends, and neither has
 * to come back: then nothing is held meanwhile, and the word is looked at again.
 */
static int32_t signalled(espix_um_proc_t *p, uint32_t uaddr, uint32_t val, waiter_t *w)
{
    if (p->as != NULL) {
        return (espix_sigcheck_mask() != 0) ? -EINTR : 0;
    }
    if (leave_woken(w)) {
        return 0;
    }
    espix_proc_nokill_leave();
    const bool got = espix_sigcheck_mask() != 0;
    espix_proc_nokill_enter();
    return got ? -EINTR : enter(p, uaddr, val, w);
}

static int32_t wait_on(espix_um_proc_t *p, uint32_t uaddr, waiter_t *w, uint32_t val, int64_t timeout_us)
{
    const TickType_t deadline = (timeout_us >= 0)
        ? xTaskGetTickCount() + (TickType_t)((timeout_us + portTICK_PERIOD_MS * 1000 - 1) / (portTICK_PERIOD_MS * 1000))
        : 0;
    int32_t r = enter(p, uaddr, val, w);
    while (r == 0 && !__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE)) {
        TickType_t ticks = portMAX_DELAY;
        if (timeout_us >= 0) {
            const int32_t left = (int32_t)(deadline - xTaskGetTickCount());
            if (left <= 0) {
                r = -ETIMEDOUT;
                break;
            }
            ticks = (TickType_t)left;
        }
        if (ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, ticks) != 0 && !__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE)) {
            r = signalled(p, uaddr, val, w);
        }
    }
    /* A wake that raced the time or a signal counts. */
    return leave_woken(w) ? 0 : r;
}

int32_t espix_um_futex_wait(espix_um_proc_t *p, uint32_t uaddr, uint32_t op, uint32_t val, int64_t timeout_us)
{
    waiter_t w = { .task = xTaskGetCurrentTaskHandle(), .owner = (op & ~ESPIX_FUTEX_PRIVATE) == ESPIX_FUTEX_WAIT_OWNER };
    if (uaddr & 3) {
        return -EINVAL;
    }
    /* What came before; from here on a signal ends the sleep, where it is looked at again. */
    if (espix_sigcheck_mask() != 0) {
        return -EINTR;
    }
    espix_proc_nokill_enter();
    const int32_t r = place_of(p, uaddr, (op & ESPIX_FUTEX_PRIVATE) != 0, &w.on) ? wait_on(p, uaddr, &w, val, timeout_us) : -EFAULT;
    espix_proc_nokill_leave();
    return r;
}

/* Wake n of those on uaddr, and have `move` more wait on `to`. How many it was, both together. */
int32_t espix_um_futex_wake(espix_um_proc_t *p, uint32_t uaddr, uint32_t op, int32_t n, int32_t move, uint32_t to)
{
    place_t from, dest = { 0 };
    int32_t woke = 0, moved = 0;
    const bool private = (op & ESPIX_FUTEX_PRIVATE) != 0;
    espix_proc_nokill_enter();
    if (!place_of(p, uaddr, private, &from) || (move > 0 && !place_of(p, to, private, &dest))) {
        espix_proc_nokill_leave();
        return -EFAULT;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* the word's new value is seen before the waiters are */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (waiter_t **pp = list_of(&from); *pp != NULL && (woke < n || moved < move); ) {
        waiter_t *const w = *pp;
        if (!same(&w->on, &from)) {
            pp = &w->next;
        } else if (woke < n) {
            wake(pp);
            woke++;
        } else {
            *pp   = w->next;
            w->on = dest;
            w->next = *list_of(&dest);
            *list_of(&dest) = w;
            moved++;
        }
    }
    xSemaphoreGive(s_lock);
    espix_proc_nokill_leave();
    return woke + moved;
}

/* A thread has ended, and is no longer found by its id: whoever waits for an owner looks again. */
void espix_um_futex_owner_gone(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < LISTS; i++) {
        for (waiter_t **pp = &s_waiting[i]; *pp != NULL; ) {
            if ((*pp)->owner) {
                wake(pp);
            } else {
                pp = &(*pp)->next;
            }
        }
    }
    xSemaphoreGive(s_lock);
}

static void lock_left(espix_um_thread_t *t, uint32_t uaddr)
{
    uint32_t *const w = (uaddr & 3) ? NULL : espix_um_user_pin(t->proc->as, uaddr, PTE_W);
    if (w == NULL) {
        return;
    }
    uint32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    bool     mine;
    do {
        mine = (v & ~(ESPIX_FUTEX_WAITERS | ESPIX_FUTEX_OWNER_DIED)) == (uint32_t)t->tid;
    } while (mine && !__atomic_compare_exchange_n(w, &v, (v & ESPIX_FUTEX_WAITERS) | ESPIX_FUTEX_OWNER_DIED, false,
                                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    espix_um_user_unpin(t->proc->as);
    if (mine && (v & ESPIX_FUTEX_WAITERS)) {
        (void)espix_um_futex_wake(t->proc, uaddr, 0, 1, 0, 0);
    }
}

void espix_um_futex_robust(espix_um_thread_t *t)
{
    enum { MOST = 2048 };       /* Linux's, for a list that goes round */
    struct espix_robust_list head;
    espix_um_as_t *const as = t->proc->as;
    if (t->robust == 0 || espix_um_copyin(as, &head, t->robust, sizeof(head)) != 0) {
        return;
    }
    uint32_t at = head.next, next;
    for (int n = 0; n < MOST && at != t->robust && espix_um_copyin(as, &next, at, sizeof(next)) == 0; n++, at = next) {
        if (at != head.pending) {
            lock_left(t, at + (uint32_t)head.offset);
        }
    }
    if (head.pending != 0) {
        lock_left(t, head.pending + (uint32_t)head.offset);
    }
    t->robust = 0;
}
