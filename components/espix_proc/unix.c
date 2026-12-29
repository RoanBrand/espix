/*
 * Unix sockets: programs on the board talking to each other. A stream, whose bytes run together, or
 * messages, with a connection (SOCK_SEQPACKET) or without (SOCK_DGRAM).
 *
 * What is sent waits in its receiver's queue, each piece in memory of its own from the sender's call to
 * the reader's, so a quiet connection holds none. A sender waits while the queue is full.
 *
 * One lock covers every socket. It is held for a few pointers at a time: a message is filled in before it
 * is queued, and read out after it is taken.
 *
 * The kernel's own sockets have no reader and no queue: a message ends in a call (espix_proc_serve_unix()).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc_priv.h"
#include "espix_unix.h"
#include "linux_abi.h"

#define TAG "unix"

#define QUEUE_MAX   (64u * 1024u)   /* bytes a socket holds unread, their records included; one message always fits */
#define BACKLOG_MAX 4096u

enum { FRESH, LISTENS, CONNECTED, CLOSED };

typedef struct {
    int               refs;
    espix_unix_name_t n;
} name_t;

struct espix_unix_msg {
    struct espix_unix_msg *next;
    int      refs;          /* its queue, and readers copying from it */
    uint32_t len, pos;      /* a stream's readers have it up to pos */
    name_t  *from;
    struct espix_ucred who;
    espix_unix_load_t *load;
    uint8_t  data[];
};

struct espix_unix {
    int      refs;          /* its owner, its peer, a listener's queue, and calls waiting on it */
    uint8_t  type, state;
    bool     binding;
    bool     waiting;       /* in a listener's queue: nobody's yet */
    bool     rd_shut, wr_shut;
    int      err;           /* SO_ERROR */
    name_t  *name;
    struct espix_unix *peer;            /* whom it sends to; a stream's stays when it has closed, for its name */
    struct espix_unix *next_bound;
    espix_unix_msg_t  *head, *tail;
    uint32_t           used, room;      /* unread bytes, and how many it takes; 0 for QUEUE_MAX */
    struct espix_unix *queue, *next;    /* a listener's connections not yet accepted */
    uint32_t           queued, backlog;
    struct espix_ucred own, peers;
    espix_unix_wait_t *waits;
    espix_proc_sink_t  sink;            /* the kernel's: whom a message goes to */
    struct espix_unix *next_all;
    const int         *holds;           /* espix_unix_held_by() */
    int                loaded;          /* holds that are loads in some queue */
    bool               lost, seen;      /* collect()'s */
};

static SemaphoreHandle_t s_lock;
static espix_unix_t     *s_bound, *s_all;
static int               s_loaded;      /* sockets in a queue, all told */

static espix_unix_load_t *s_dropped;    /* loads to let go of, once the lock is given */
static TaskHandle_t       s_dropper;    /* who is doing it: letting go of a socket can drop more */

esp_err_t espix_unix_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
    return (s_lock != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Killed only outside these, so none is left locked, nor a wait in a list. */
static void lock(void)
{
    espix_proc_nokill_enter();
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    if (s_dropped != NULL && s_dropper == NULL) {
        s_dropper = xTaskGetCurrentTaskHandle();
        while (s_dropped != NULL) {
            espix_unix_load_t *const l = s_dropped;
            s_dropped = l->next;
            xSemaphoreGive(s_lock);
            l->drop(l);
            xSemaphoreTake(s_lock, portMAX_DELAY);
        }
        s_dropper = NULL;
    }
    xSemaphoreGive(s_lock);
    espix_proc_nokill_leave();
}

static void *mem(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}

/* ------------------------------------------------------------------ */
/* References; all with the lock                                       */
/* ------------------------------------------------------------------ */

static name_t *name_ref(name_t *n)
{
    if (n != NULL) {
        n->refs++;
    }
    return n;
}

static void name_unref(name_t *n)
{
    if (n != NULL && --n->refs == 0) {
        free(n);
    }
}

/* A load goes into a queue, or out of one. */
static void load_count(const espix_unix_load_t *l, int by)
{
    for (uint32_t i = 0; l != NULL && i < l->nsocks; i++) {
        l->socks[i]->loaded += by;
        s_loaded += by;
    }
}

static void msg_unref(espix_unix_msg_t *m)
{
    if (--m->refs == 0) {
        name_unref(m->from);
        if (m->load != NULL) {
            load_count(m->load, -1);
            m->load->next = s_dropped;
            s_dropped     = m->load;
        }
        free(m);
    }
}

static void unref(espix_unix_t *u)
{
    if (u != NULL && --u->refs == 0) {
        name_unref(u->name);
        espix_unix_t *const peer = u->peer;
        for (espix_unix_t **pp = &s_all; *pp != NULL; pp = &(*pp)->next_all) {
            if (*pp == u) {
                *pp = u->next_all;
                break;
            }
        }
        free(u);
        unref(peer);
    }
}

/* What a wait is for: something to read or a change of the socket's state, or room in its queue. */
enum { NEWS = 1, ROOM = 2 };

static void wake(const espix_unix_t *u, unsigned what)
{
    for (const espix_unix_wait_t *w = u->waits; w != NULL; w = w->next) {
        if (!(w->what & what)) {
            continue;
        }
        if (w->fd >= 0) {
            (void)espix_fs_wake_notify(w->fd);
        } else if (w->sem != NULL) {
            (void)xSemaphoreGive(w->sem);
        } else {
            (void)xTaskNotifyGiveIndexed(w->task, ESPIX_NOTIFY_SIG_IDX);
        }
    }
}

static void wait_link(espix_unix_t *u, espix_unix_wait_t *w)
{
    u->refs++;
    w->next  = u->waits;
    u->waits = w;
}

static void wait_unlink(espix_unix_t *u, espix_unix_wait_t *w)
{
    for (espix_unix_wait_t **pp = &u->waits; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == w) {
            *pp = w->next;
            break;
        }
    }
    unref(u);
}

/* ------------------------------------------------------------------ */
/* Waiting                                                             */
/* ------------------------------------------------------------------ */

typedef int32_t (*attempt_t)(void *op, espix_unix_t **other);

/* `attempt` with the lock, until it says other than -EAGAIN: it waits for news of u, and for room in *other if it names one. */
static int32_t until(espix_unix_t *u, attempt_t attempt, void *op, bool block, int64_t deadline)
{
    bool asked = false, late = false;
    lock();
    for (;;) {
        espix_unix_t *other = NULL;
        const int32_t r = attempt(op, &other);
        if (r != -EAGAIN || !block || late) {
            unlock();
            return r;
        }
        if (!asked) {
            /* Outside the lock, as a handler may run in it; one sent from here on ends the wait below. */
            unlock();
            if (espix_sigcheck_io()) {
                return -EINTR;
            }
            asked = true;
            lock();
            continue;
        }
        espix_unix_wait_t on_u     = { .task = xTaskGetCurrentTaskHandle(), .fd = -1, .what = NEWS };
        espix_unix_wait_t on_other = { .task = on_u.task, .fd = -1, .what = ROOM };
        wait_link(u, &on_u);
        if (other != NULL) {
            wait_link(other, &on_other);
        }
        xSemaphoreGive(s_lock);
        const int64_t left = (deadline >= 0) ? MAX(deadline - esp_timer_get_time(), 0) : 1000000;
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE,
                                      (TickType_t)espix_ticks_from_us(MIN(left, 1000000), configTICK_RATE_HZ, portMAX_DELAY));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        wait_unlink(u, &on_u);
        if (other != NULL) {
            wait_unlink(other, &on_other);
        }
        late  = deadline >= 0 && esp_timer_get_time() >= deadline;
        asked = false;
    }
}

/* ------------------------------------------------------------------ */
/* Sockets and names                                                   */
/* ------------------------------------------------------------------ */

static bool connects(const espix_unix_t *u)
{
    return u->type != SOCK_DGRAM;
}

static struct espix_ucred caller(void)
{
    const espix_proc_slot_t *const slot = espix_proc_self();
    return (slot != NULL) ? (struct espix_ucred){ .pid = slot->info.pid, .uid = slot->info.uid, .gid = slot->info.gid }
                          : (struct espix_ucred){ .pid = 1 };
}

espix_unix_t *espix_unix_new(int type)
{
    espix_unix_t *const u = mem(sizeof(*u));
    if (u != NULL) {
        *u = (espix_unix_t){ .refs = 1, .type = (uint8_t)type, .state = FRESH, .own = caller(),
                             .peers = { .uid = UINT32_MAX, .gid = UINT32_MAX } };
        lock();
        u->next_all = s_all;
        s_all       = u;
        unlock();
    }
    return u;
}

/* One that was never anybody's. */
static void discard(espix_unix_t *u)
{
    if (u != NULL) {
        lock();
        unref(u);
        unlock();
    }
}

static void join(espix_unix_t *a, espix_unix_t *b)
{
    a->peer = b;
    b->peer = a;
    a->refs++;
    b->refs++;
    if (connects(a)) {
        a->state = b->state = CONNECTED;
    }
}

int espix_unix_pair(int type, espix_unix_t *out[2])
{
    out[0] = espix_unix_new(type);
    out[1] = espix_unix_new(type);
    if (out[0] == NULL || out[1] == NULL) {
        discard(out[0]);
        discard(out[1]);
        return -ENOMEM;
    }
    lock();
    join(out[0], out[1]);
    out[0]->peers = out[1]->peers = out[0]->own;
    unlock();
    return 0;
}

static void flush(espix_unix_t *u)
{
    for (espix_unix_msg_t *m = u->head, *next; m != NULL; m = next) {
        next = m->next;
        msg_unref(m);
    }
    u->head = u->tail = NULL;
    u->used = 0;
}

/* reset: what it holds is lost to a peer that thought it was read. */
static void close_locked(espix_unix_t *u, bool reset)
{
    for (espix_unix_t **pp = &s_bound; *pp != NULL; pp = &(*pp)->next_bound) {
        if (*pp == u) {
            *pp = u->next_bound;
            break;
        }
    }
    u->state = CLOSED;
    espix_unix_t *const peer = u->peer;
    u->peer = NULL;
    if (peer != NULL && connects(u)) {
        peer->rd_shut = peer->wr_shut = true;
        if (reset || u->head != NULL) {
            peer->err = ECONNRESET;
        }
        wake(peer, NEWS | ROOM);
    }
    unref(peer);
    flush(u);
    for (espix_unix_t *q = u->queue, *next; q != NULL; q = next) {
        next = q->next;
        close_locked(q, true);
    }
    u->queue = NULL;
    wake(u, NEWS | ROOM);
    unref(u);
}

/*
 * Every socket only loads hold is lost, unless its load is in the queue of one that is not. A lost one's queue
 * is emptied, which gives up what it holds.
 */
static void collect(void)
{
    if (s_loaded == 0) {
        return;
    }
    for (espix_unix_t *u = s_all; u != NULL; u = u->next_all) {
        /* A connection not yet accepted is its listener's to keep. */
        u->lost = u->waiting || (u->loaded > 0 && u->holds != NULL && __atomic_load_n(u->holds, __ATOMIC_ACQUIRE) == u->loaded);
        u->seen = false;
    }
    for (bool more = true; more; ) {
        more = false;
        for (espix_unix_t *u = s_all; u != NULL; u = u->next_all) {
            if (u->lost || u->seen) {
                continue;
            }
            u->seen = more = true;
            for (espix_unix_t *q = u->queue; q != NULL; q = q->next) {
                q->lost = false;
            }
            for (const espix_unix_msg_t *m = u->head; m != NULL; m = m->next) {
                for (uint32_t i = 0; m->load != NULL && i < m->load->nsocks; i++) {
                    m->load->socks[i]->lost = false;
                }
            }
        }
    }
    for (espix_unix_t *u = s_all; u != NULL; u = u->next_all) {
        if (u->lost) {
            flush(u);
        }
    }
}

void espix_unix_held_by(espix_unix_t *u, const int *refs)
{
    u->holds = refs;
}

void espix_unix_collect(void)
{
    lock();
    collect();
    unlock();
}

void espix_unix_close(espix_unix_t *u)
{
    lock();
    u->holds = NULL;
    close_locked(u, false);
    collect();
    unlock();
}

static espix_unix_t *find(const espix_unix_name_t *n)
{
    for (espix_unix_t *u = s_bound; u != NULL; u = u->next_bound) {
        const espix_unix_name_t *const have = &u->name->n;
        if (have->id == n->id && (n->id != 0 || (have->len == n->len && memcmp(have->text, n->text, n->len) == 0))) {
            return u;
        }
    }
    return NULL;
}

int espix_unix_bind_begin(espix_unix_t *u)
{
    lock();
    const bool may = u->name == NULL && !u->binding && u->state == FRESH;
    u->binding |= may;
    unlock();
    return may ? 0 : -EINVAL;
}

int espix_unix_bind_end(espix_unix_t *u, const espix_unix_name_t *name)
{
    name_t *const n = (name != NULL) ? mem(sizeof(*n)) : NULL;
    int r = 0;
    lock();
    u->binding = false;
    if (n != NULL && name->id == 0 && find(name) != NULL) {
        r = -EADDRINUSE;
    } else if (n != NULL) {
        *n = (name_t){ .refs = 1, .n = *name };
        u->name       = n;
        u->next_bound = s_bound;
        s_bound       = u;
    } else if (name != NULL) {
        r = -ENOMEM;
    }
    unlock();
    if (r == -EADDRINUSE) {
        free(n);
    }
    return r;
}

int espix_unix_listen(espix_unix_t *u, int backlog)
{
    int r = 0;
    lock();
    if (!connects(u)) {
        r = -EOPNOTSUPP;
    } else if (u->name == NULL || (u->state != FRESH && u->state != LISTENS)) {
        r = -EINVAL;
    } else {
        u->state   = LISTENS;
        u->backlog = MIN((unsigned)backlog, BACKLOG_MAX);
        u->own     = caller();
        wake(u, NEWS);
    }
    unlock();
    return r;
}

/* ------------------------------------------------------------------ */
/* Connecting                                                          */
/* ------------------------------------------------------------------ */

/* A datagram socket that has chosen its peer hears no other. */
static bool may_send(const espix_unix_t *u, const espix_unix_t *to)
{
    return to->peer == NULL || to->peer == u;
}

typedef struct {
    espix_unix_t            *u, *end;       /* end: what accept() will return */
    const espix_unix_name_t *to;
} connect_t;

static int32_t try_connect(void *op, espix_unix_t **other)
{
    connect_t *const    c = op;
    espix_unix_t *const u = c->u;
    if (connects(u) && u->state != FRESH) {
        return (u->state == CONNECTED) ? -EISCONN : -EINVAL;
    }
    espix_unix_t *const to = find(c->to);
    if (to == NULL) {
        return -ECONNREFUSED;
    }
    if (to->type != u->type) {
        return -EPROTOTYPE;
    }
    if (!connects(u)) {
        if (!may_send(u, to)) {
            return -EPERM;
        }
        if (u->peer != to) {
            unref(u->peer);
            u->peer = to;
            to->refs++;
            flush(u);
        }
        wake(u, NEWS | ROOM);
        return 0;
    }
    if (to->state != LISTENS || to->rd_shut) {
        return -ECONNREFUSED;
    }
    if (to->queued > to->backlog) {
        *other = to;
        return -EAGAIN;
    }
    espix_unix_t *const end = c->end;
    c->end     = NULL;
    end->own   = to->own;
    end->peers = caller();
    end->name  = name_ref(to->name);
    u->peers   = to->own;
    join(u, end);
    espix_unix_t **last = &to->queue;
    while (*last != NULL) {
        last = &(*last)->next;
    }
    *last = end;                /* its owner's reference is the queue's until it is accepted */
    end->waiting = true;
    to->queued++;
    wake(to, NEWS);
    wake(u, NEWS);
    return 0;
}

int espix_unix_connect(espix_unix_t *u, const espix_unix_name_t *to, bool block, int64_t deadline)
{
    if (to == NULL) {
        lock();
        if (!connects(u)) {
            unref(u->peer);
            u->peer = NULL;
            flush(u);
        }
        unlock();
        return connects(u) ? -EINVAL : 0;
    }
    connect_t c = { .u = u, .to = to };
    if (connects(u) && (c.end = espix_unix_new(u->type)) == NULL) {
        return -ENOMEM;
    }
    const int r = until(u, try_connect, &c, block, deadline);
    discard(c.end);
    return r;
}

typedef struct {
    espix_unix_t *u, *got;
} accept_t;

static int32_t try_accept(void *op, espix_unix_t **other)
{
    (void)other;
    accept_t *const     a = op;
    espix_unix_t *const u = a->u;
    if (u->state != LISTENS || (u->queue == NULL && u->rd_shut)) {
        return -EINVAL;
    }
    if (u->queue == NULL) {
        return -EAGAIN;
    }
    a->got   = u->queue;
    u->queue = a->got->next;
    a->got->next    = NULL;
    a->got->waiting = false;
    u->queued--;
    wake(u, ROOM);
    return 0;
}

int espix_unix_accept(espix_unix_t *u, espix_unix_t **out, bool block, int64_t deadline)
{
    if (!connects(u)) {
        return -EOPNOTSUPP;
    }
    accept_t a = { .u = u };
    const int r = until(u, try_accept, &a, block, deadline);
    *out = a.got;
    return r;
}

/* ------------------------------------------------------------------ */
/* Messages                                                            */
/* ------------------------------------------------------------------ */

espix_unix_msg_t *espix_unix_msg_new(uint32_t len)
{
    espix_unix_msg_t *const m = mem(sizeof(*m) + len + 1);
    if (m != NULL) {
        *m = (espix_unix_msg_t){ .refs = 1, .len = len, .who = caller() };
        m->data[len] = '\0';
    }
    return m;
}

uint8_t *espix_unix_msg_data(espix_unix_msg_t *m)
{
    return m->data;
}

void espix_unix_msg_load(espix_unix_msg_t *m, espix_unix_load_t *l, const struct espix_ucred *who)
{
    m->load = l;
    m->who  = (who != NULL) ? *who : m->who;
}

void espix_unix_msg_free(espix_unix_msg_t *m)
{
    free(m);
}

static uint32_t weight(const espix_unix_msg_t *m)
{
    return sizeof(*m) + m->len;
}

typedef struct {
    espix_unix_t            *u;
    const espix_unix_name_t *to;
    espix_unix_msg_t        *m;
    espix_proc_sink_t        sink;
} send_t;

static int32_t try_send(void *op, espix_unix_t **other)
{
    send_t *const       s = op;
    espix_unix_t *const u = s->u;
    if (u->type == LX_SOCK_SEQPACKET && u->err != 0) {
        const int err = u->err;
        u->err = 0;
        return -err;
    }
    if (connects(u) && u->state != CONNECTED) {
        return -ENOTCONN;
    }
    if (u->wr_shut) {
        return -EPIPE;
    }
    espix_unix_t *const to = (s->to != NULL && !connects(u)) ? find(s->to) : u->peer;
    if (to == NULL) {
        return (s->to != NULL) ? -ECONNREFUSED : -ENOTCONN;
    }
    if (to->state == CLOSED) {
        u->peer = NULL;         /* a datagram socket's: a stream's has shut it already */
        unref(to);
        return -ECONNREFUSED;
    }
    if (to->type != u->type) {
        return -EPROTOTYPE;
    }
    if (!connects(u) && !may_send(u, to)) {
        return -EPERM;
    }
    if (to->rd_shut) {
        return -EPIPE;
    }
    if (to->sink != NULL) {
        s->sink = to->sink;
        return 0;
    }
    if (to->head != NULL && to->used + weight(s->m) > (to->room ? to->room : QUEUE_MAX)) {
        *other = to;
        return -EAGAIN;
    }
    s->m->from = name_ref(u->name);
    load_count(s->m->load, 1);
    if (to->tail != NULL) {
        to->tail->next = s->m;
    } else {
        to->head = s->m;
    }
    to->tail  = s->m;
    to->used += weight(s->m);
    wake(to, NEWS);
    return 0;
}

int espix_unix_send(espix_unix_t *u, const espix_unix_name_t *to, espix_unix_msg_t *m, bool block, int64_t deadline)
{
    if (to != NULL && u->type == SOCK_STREAM) {
        lock();
        const bool connected = u->state == CONNECTED;
        unlock();
        return connected ? -EISCONN : -EOPNOTSUPP;
    }
    send_t s = { .u = u, .to = to, .m = m };
    const int r = until(u, try_send, &s, block, deadline);
    if (r == 0 && s.sink != NULL) {
        espix_proc_nokill_enter();
        s.sink((char *)m->data, m->len, &m->who);
        if (m->load != NULL) {
            m->load->drop(m->load);
        }
        free(m);
        espix_proc_nokill_leave();
    }
    return r;
}

esp_err_t espix_proc_serve_unix(const char *path, espix_proc_sink_t sink)
{
    espix_unix_name_t n = { .len = strlen(path) + 1 };
    strlcpy(n.text, path, sizeof(n.text));
    for (char *p = n.text; (p = strchr(p + 1, '/')) != NULL; *p = '/') {
        *p = '\0';
        (void)mkdir(n.text, 0755);
    }
    espix_unix_t *const u = espix_unix_new(SOCK_DGRAM);
    int r = (u == NULL) ? -ENOMEM : (espix_fs_mknod(path, S_IFSOCK | 0666, &n.id) != 0) ? -errno : 0;
    if (r == 0) {
        u->sink = sink;
        r = espix_unix_bind_end(u, &n);
    }
    if (r != 0) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: cannot be served: errno %d", path, -r);
    }
    return (r == 0) ? ESP_OK : ESP_FAIL;
}

typedef struct {
    espix_unix_t     *u;
    uint32_t          want, skip;       /* skip: what a peek has had already */
    bool              peek, more;       /* more: there is some to give back already */
    const struct espix_ucred *after;    /* whose, when it is not to be mixed with another's */
    espix_unix_msg_t *m;                /* held; NULL at the end, or where another sender's begin */
    espix_unix_load_t *load;
    bool              mine;             /* no queue and no other reader has it */
    uint32_t          at, n;
} recv_t;

static int32_t try_recv(void *op, espix_unix_t **other)
{
    (void)other;
    recv_t *const       r = op;
    espix_unix_t *const u = r->u;
    const bool stream = u->type == SOCK_STREAM;
    if (connects(u) && u->state != CONNECTED) {
        return stream ? -EINVAL : -ENOTCONN;
    }
    espix_unix_msg_t *m = u->head;
    for (; m != NULL && r->skip >= m->len - m->pos && r->skip > 0; m = m->next) {
        r->skip -= m->len - m->pos;
    }
    if (m != NULL && r->after != NULL && memcmp(r->after, &m->who, sizeof(m->who)) != 0) {
        return 0;
    }
    if (m == NULL && r->more) {
        return -EAGAIN;         /* an error or the end is for the next call */
    }
    if (m == NULL) {
        const int err = u->err;
        u->err = 0;
        return (err != 0) ? -err : u->rd_shut ? 0 : -EAGAIN;
    }
    m->refs++;
    r->m  = m;
    r->at = m->pos + r->skip;
    r->n  = MIN(r->want, m->len - r->at);
    if (r->peek) {
        return 0;
    }
    r->load = m->load;
    m->load = NULL;
    load_count(r->load, -1);
    m->pos += stream ? r->n : m->len;
    if (m->pos == m->len) {
        u->head = m->next;
        u->tail = (u->head != NULL) ? u->tail : NULL;
        u->used -= weight(m);
        msg_unref(m);
        r->mine = m->refs == 1 && m->from == NULL;
        wake(u, ROOM);
    }
    return 0;
}

int32_t espix_unix_recv(espix_unix_t *u, espix_unix_rx_t *rx, bool block, int64_t deadline)
{
    const bool stream = u->type == SOCK_STREAM;
    uint32_t done = 0;
    rx->whole    = 0;
    rx->from.len    = 0;
    rx->from.family = 0;
    rx->load     = NULL;
    do {
        recv_t r = { .u = u, .want = rx->want - done, .skip = rx->peek ? done : 0, .peek = rx->peek,
                     .more = done > 0 && !rx->all, .after = (done > 0 && rx->one) ? &rx->who : NULL };
        int32_t err = until(u, try_recv, &r, block && (done == 0 || rx->all), deadline);
        if (err != 0 || r.m == NULL) {
            return (done > 0) ? (int32_t)done : err;
        }
        err = (r.n > 0) ? rx->put(rx->ctx, done, r.m->data + r.at, r.n) : 0;
        rx->load = r.load;
        if (done == 0) {
            rx->whole = r.m->len;
            rx->who   = r.m->who;
            if (r.m->from != NULL) {
                rx->from = r.m->from->n;
            }
        }
        if (r.mine) {
            free(r.m);
        } else {
            lock();
            msg_unref(r.m);
            unlock();
        }
        if (err != 0) {
            return (done > 0) ? (int32_t)done : err;
        }
        done += r.n;
    } while (stream && done < rx->want && rx->load == NULL);
    return (int32_t)done;
}

/* ------------------------------------------------------------------ */
/* The rest                                                            */
/* ------------------------------------------------------------------ */

int espix_unix_shutdown(espix_unix_t *u, int how)
{
    if (how < 0 || how > 2) {
        return -EINVAL;
    }
    const bool rd = how != 1, wr = how != 0;
    lock();
    u->rd_shut |= rd;
    u->wr_shut |= wr;
    if (connects(u) && u->peer != NULL) {
        u->peer->rd_shut |= wr;
        u->peer->wr_shut |= rd;
        wake(u->peer, NEWS | ROOM);
    }
    wake(u, NEWS | ROOM);
    unlock();
    return 0;
}

int espix_unix_type(const espix_unix_t *u)
{
    return u->type;
}

int espix_unix_name(espix_unix_t *u, bool peer, espix_unix_name_t *out)
{
    out->len    = 0;
    out->family = 0;
    lock();
    const espix_unix_t *const of = peer ? u->peer : u;
    if (of != NULL && of->name != NULL) {
        *out = of->name->n;
    }
    unlock();
    return (of != NULL) ? 0 : -ENOTCONN;
}

int32_t espix_unix_unread(espix_unix_t *u)
{
    int32_t n = 0;
    lock();
    if (u->state == LISTENS) {
        n = -EINVAL;
    } else if (u->type != SOCK_STREAM) {
        n = (u->head != NULL) ? (int32_t)u->head->len : 0;
    } else {
        for (const espix_unix_msg_t *m = u->head; m != NULL; m = m->next) {
            n += (int32_t)(m->len - m->pos);
        }
    }
    unlock();
    return n;
}

int espix_unix_error(espix_unix_t *u)
{
    lock();
    const int err = u->err;
    u->err = 0;
    unlock();
    return err;
}

bool espix_unix_listening(espix_unix_t *u)
{
    return u->state == LISTENS;
}

void espix_unix_peercred(espix_unix_t *u, struct espix_ucred *out)
{
    lock();
    *out = u->peers;
    unlock();
}

/* ------------------------------------------------------------------ */
/* poll                                                                */
/* ------------------------------------------------------------------ */

static short events_of(const espix_unix_t *u)
{
    short ev = 0;
    if (u->head != NULL || u->queue != NULL || u->rd_shut) {
        ev |= LX_POLLIN | LX_POLLRDNORM;
    }
    if (u->rd_shut) {
        ev |= LX_POLLRDHUP;
    }
    if ((u->rd_shut && u->wr_shut) || (connects(u) && u->state == FRESH)) {
        ev |= LX_POLLHUP;
    }
    if (u->err != 0) {
        ev |= LX_POLLERR;
    }
    /* Half the queue, so a program that writes when told to is not told for every byte read. */
    if (u->state != LISTENS && (u->peer == NULL || u->peer->used <= QUEUE_MAX / 2)) {
        ev |= LX_POLLOUT | LX_POLLWRNORM;
    }
    return ev;
}

static bool look(espix_unix_poll_t *p, int n)
{
    bool any = false;
    for (int i = 0; i < n; i++) {
        p[i].revents = events_of(p[i].u) & (p[i].events | LX_POLL_ERRS);
        any |= p[i].revents != 0;
    }
    return any;
}

void espix_unix_set_room(espix_unix_t *u, uint32_t bytes)
{
    u->room = bytes;
}

bool espix_unix_poll_look(espix_unix_poll_t *p, int n)
{
    lock();
    const bool any = look(p, n);
    unlock();
    return any;
}

bool espix_unix_poll_begin(espix_unix_poll_t *p, int n, int fd, SemaphoreHandle_t sem)
{
    lock();
    for (int i = 0; i < n; i++) {
        p[i].on_u    = (espix_unix_wait_t){ .task = xTaskGetCurrentTaskHandle(), .fd = fd, .sem = sem, .what = NEWS };
        p[i].on_peer = (espix_unix_wait_t){ .task = xTaskGetCurrentTaskHandle(), .fd = fd, .sem = sem, .what = ROOM };
        p[i].peer = p[i].u->peer;
        wait_link(p[i].u, &p[i].on_u);
        if (p[i].peer != NULL) {
            wait_link(p[i].peer, &p[i].on_peer);
        }
    }
    const bool any = look(p, n);
    xSemaphoreGive(s_lock);         /* and no kill until poll_end() */
    return any;
}

bool espix_unix_poll_end(espix_unix_poll_t *p, int n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        wait_unlink(p[i].u, &p[i].on_u);
        if (p[i].peer != NULL) {
            wait_unlink(p[i].peer, &p[i].on_peer);
        }
    }
    const bool any = look(p, n);
    unlock();
    return any;
}

size_t espix_proc_unix_text(char *buf, size_t cap)
{
    size_t n = (size_t)snprintf(buf, cap, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    unsigned num = 0;           /* not where it is: a program is not told the kernel's addresses */
    lock();
    for (const espix_unix_t *u = s_all; u != NULL && n < cap; u = u->next_all) {
        /* An abstract name's NULs are written as @. */
        char at[ESPIX_UNIX_PATH + 2] = "";
        const uint32_t len = (u->name != NULL) ? u->name->n.len : 0;
        for (uint32_t i = 0; i < len; i++) {
            const char ch = u->name->n.text[i];
            at[0]     = ' ';
            at[i + 1] = (ch != '\0') ? ch : (i + 1 < len || i == 0) ? '@' : '\0';
        }
        n += (size_t)snprintf(buf + n, cap - n, "%08x: %08X 00000000 %08X %04X %02X %5d%s\n", num++,
                              (unsigned)u->refs, (u->state == LISTENS) ? 0x10000u : 0u, u->type, (u->state == CONNECTED) ? 3 : 1, 0, at);
    }
    unlock();
    return MIN(n, cap - 1);
}
