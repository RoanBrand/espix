/*
 * Advisory file locks, by Linux's rules: fcntl()'s on ranges of bytes, held by a process or by one
 * open of the file, and flock()'s on the whole of it, held by an open and blind to the others.
 *
 * They hang off the file's node, which every open of the file shares, so they last no longer than it
 * is open. The lists change with the mount's lock held; the waiters have a lock of their own, since
 * a deadlock can go through files on two mounts.
 */
#include <errno.h>
#include <stdlib.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"

#include "espix_mem.h"
#include "espix_task.h"
#include "espix_vfs_priv.h"

#define LOCKS_MAX 1024      /* in the whole system, so no app fills PSRAM with them */
#define WAITS_MAX 32

struct espix_file_lock {
    struct espix_file_lock *next;
    const void             *owner;
    int64_t                 start, end;     /* end is the last byte; INT64_MAX for all there will be */
    int32_t                 pid;
    bool                    whole, exclusive;
};
typedef struct espix_file_lock flk_t;

/* Asleep until a lock on `node` goes: `blocker` holds what `owner` wants. */
typedef struct {
    TaskHandle_t  task;     /* NULL: free */
    const node_t *node;
    const void   *owner, *blocker;
} wait_t;

static EXT_RAM_BSS_ATTR wait_t s_waits[WAITS_MAX];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_count;

int espix_locks_count(void)
{
    return __atomic_load_n(&s_count, __ATOMIC_RELAXED);
}

static flk_t *lock_new(const flk_t *from)
{
    flk_t *const k = (espix_locks_count() < LOCKS_MAX) ? espix_malloc(sizeof(*k)) : NULL;
    if (k != NULL) {
        *k = *from;
        __atomic_add_fetch(&s_count, 1, __ATOMIC_RELAXED);
    }
    return k;
}

static void lock_free(flk_t *k)
{
    if (k != NULL) {
        heap_caps_free(k);
        __atomic_sub_fetch(&s_count, 1, __ATOMIC_RELAXED);
    }
}

static void lock_unlink(flk_t **at)
{
    flk_t *const k = *at;
    *at = k->next;
    lock_free(k);
}

static void push(node_t *n, flk_t *k)
{
    k->next  = n->locks;
    n->locks = k;
}

/* ------------------------------------------------------------------ */
/* Waiting                                                             */
/* ------------------------------------------------------------------ */

static void wake(const node_t *n)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < WAITS_MAX; i++) {
        if (s_waits[i].task != NULL && s_waits[i].node == n) {
            xTaskNotifyGiveIndexed(s_waits[i].task, ESPIX_NOTIFY_SIG_IDX);
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

void espix_locks_unwait(TaskHandle_t task)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < WAITS_MAX; i++) {
        if (s_waits[i].task == task) {
            s_waits[i] = (wait_t){ 0 };
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

/* Whether who waits, over however many others, for a lock `owner` holds. */
static bool waits_for_locked(const void *who, const void *owner)
{
    for (int hops = 0; hops < WAITS_MAX && who != NULL; hops++) {
        if (who == owner) {
            return true;
        }
        const void *next = NULL;
        for (int i = 0; i < WAITS_MAX && next == NULL; i++) {
            next = (s_waits[i].task != NULL && s_waits[i].owner == who) ? s_waits[i].blocker : NULL;
        }
        who = next;
    }
    return false;
}

/* The caller will sleep until the node's locks change: -EAGAIN, or why it may not. */
static int wait_add(const node_t *n, TaskHandle_t task, const flk_t *want, const void *blocker, bool process)
{
    int r = -ENOLCK;
    portENTER_CRITICAL(&s_mux);
    if (process && waits_for_locked(blocker, want->owner)) {
        r = -EDEADLK;
    }
    for (int i = 0; i < WAITS_MAX && r == -ENOLCK; i++) {
        if (s_waits[i].task == NULL) {
            s_waits[i] = (wait_t){ .task = task, .node = n, .owner = want->owner, .blocker = blocker };
            r = -EAGAIN;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return r;
}

/* ------------------------------------------------------------------ */
/* Locks                                                               */
/* ------------------------------------------------------------------ */

/* The first, by where it starts, that stands in the way of want. */
static const flk_t *conflict(const node_t *n, const flk_t *want)
{
    const flk_t *found = NULL;
    for (const flk_t *k = n->locks; k != NULL; k = k->next) {
        if (k->whole == want->whole && k->owner != want->owner && (k->exclusive || want->exclusive) &&
            k->start <= want->end && want->start <= k->end && (found == NULL || k->start < found->start)) {
            found = k;
        }
    }
    return found;
}

/* The range taken out of what its owner holds there, which it cuts in two at most once: `spare` is for that. */
static void carve(node_t *n, const flk_t *want, flk_t **spare)
{
    for (flk_t **at = &n->locks; *at != NULL;) {
        flk_t *const k = *at;
        if (k->whole || k->owner != want->owner || k->start > want->end || want->start > k->end) {
            at = &k->next;
        } else if (k->start >= want->start && k->end <= want->end) {
            lock_unlink(at);
        } else if (k->start < want->start && k->end > want->end) {
            flk_t *const right = *spare;
            *spare       = NULL;
            *right       = *k;
            right->start = want->end + 1;
            k->end       = want->start - 1;
            push(n, right);
            return;
        } else {
            if (k->start < want->start) {
                k->end = want->start - 1;
            } else {
                k->start = want->end + 1;
            }
            at = &k->next;
        }
    }
}

/* want grown over its owner's locks of the same kind that touch it, which go. */
static void merge(node_t *n, flk_t *want)
{
    for (flk_t **at = &n->locks; *at != NULL;) {
        flk_t *const k = *at;
        if (!k->whole && k->owner == want->owner && k->exclusive == want->exclusive &&
            (k->start == 0 || k->start - 1 <= want->end) && (want->start == 0 || want->start - 1 <= k->end)) {
            want->start = MIN(want->start, k->start);
            want->end   = MAX(want->end, k->end);
            lock_unlink(at);
            at = &n->locks;     /* it may touch more now */
        } else {
            at = &k->next;
        }
    }
}

/* flock() again on the same open: the old lock goes before the new one is asked for, as Linux does it. */
static bool replaced(node_t *n, const flk_t *want, bool unlock)
{
    for (flk_t **at = &n->locks; *at != NULL; at = &(*at)->next) {
        if ((*at)->whole && (*at)->owner == want->owner) {
            if (!unlock && (*at)->exclusive == want->exclusive) {
                return true;
            }
            lock_unlink(at);
            wake(n);
            break;
        }
    }
    return unlock;
}

int espix_locks_set(node_t *n, const espix_fs_lock_t *l, const void *owner, int64_t start, int64_t end, TaskHandle_t waiter)
{
    const bool unlock = l->type == ESPIX_LOCK_NONE;
    flk_t want = { .owner = owner, .start = start, .end = end, .pid = l->pid, .whole = l->whole,
                   .exclusive = l->type == ESPIX_LOCK_EXCLUSIVE };

    if (waiter != NULL) {
        espix_locks_unwait(waiter);
    }
    if (l->whole && replaced(n, &want, unlock)) {
        return 0;
    }
    const flk_t *const in_way = unlock ? NULL : conflict(n, &want);
    if (in_way != NULL) {
        return (waiter == NULL) ? -EAGAIN : wait_add(n, waiter, &want, in_way->owner, l->process != NULL);
    }
    /* Both made before anything changes, so running out leaves it as it was. */
    flk_t *mine = unlock ? NULL : lock_new(&want), *spare = l->whole ? NULL : lock_new(&want);
    if ((!unlock && mine == NULL) || (!l->whole && spare == NULL)) {
        lock_free(mine);
        lock_free(spare);
        return -ENOLCK;
    }
    if (!l->whole) {
        if (mine != NULL) {
            merge(n, mine);
        }
        carve(n, &want, &spare);
        lock_free(spare);
    }
    if (mine != NULL) {
        push(n, mine);
    }
    wake(n);
    return 0;
}

void espix_locks_test(const node_t *n, espix_fs_lock_t *l, const void *owner, int64_t start, int64_t end)
{
    const flk_t want = { .owner = owner, .start = start, .end = end, .exclusive = l->type == ESPIX_LOCK_EXCLUSIVE };
    const flk_t *const k = conflict(n, &want);
    if (k == NULL) {
        l->type = ESPIX_LOCK_NONE;
        return;
    }
    l->type   = k->exclusive ? ESPIX_LOCK_EXCLUSIVE : ESPIX_LOCK_SHARED;
    l->whence = SEEK_SET;
    l->start  = k->start;
    l->len    = (k->end == INT64_MAX) ? 0 : k->end - k->start + 1;
    l->pid    = k->pid;
}

void espix_locks_drop(node_t *n, const void *owner)
{
    bool any = false;
    for (flk_t **at = &n->locks; *at != NULL;) {
        if (owner == NULL || (*at)->owner == owner) {
            lock_unlink(at);
            any = true;
        } else {
            at = &(*at)->next;
        }
    }
    if (any || owner == NULL) {
        wake(n);
    }
}
