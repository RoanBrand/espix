/*
 * Pipes: a ring between two VFS descriptors, its reading end and its writing
 * end, for M-mode and U-mode apps alike. A read waits for data or the last
 * writer's close (the end), a write for room or the last reader's close
 * (EPIPE); either wait ends early for a signal, as a terminal's read does.
 * Writes of PIPE_BUF or less are never interleaved with another's.
 *
 * The kernel may hold the writing end itself (espix_kpipe_*), to hand an app a
 * stream of records it can poll beside its sockets: a window's events.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_vfs.h"

#include "espix_kernel.h"
#include "espix_proc_priv.h"

#define TAG "pipe"

#define PIPES       32
#define PIPE_SIZE   4096
#define PIPE_ATOMIC 512     /* PIPE_BUF */
#define WAITERS     4

#ifndef FIONREAD
#define FIONREAD 0x4004667f
#define FIONBIO  0x8004667e
#endif

/* IDF's reverse lookup, as espix_fs/vfs.c declares it: which driver a descriptor is, and its local number. */
const void *get_vfs_for_fd(int fd);
const void *get_vfs_for_index(int index);
int get_local_fd(const void *vfs, int fd);

typedef struct sel {
    struct espix_pipe   *pipe;          /* held */
    int                  local;
    esp_vfs_select_sem_t sem;
    fd_set              *set;           /* the one asked about, or NULL */
    struct sel          *next_in_pipe;
    struct sel          *next_in_call;
} sel_t;

typedef struct espix_pipe {
    int               index;            /* in s_pipes */
    int               refs;             /* under s_table: each open end, select and call under way */
    SemaphoreHandle_t lock;
    uint8_t          *buf;
    uint32_t          rd, wr;           /* free-running; used = wr - rd */
    uint8_t           ends[2];          /* descriptors open on each end */
    bool              nonblock[2];
    TaskHandle_t      waiters[WAITERS];
    sel_t            *selects;
} pipe_t;

static pipe_t      *s_pipes[PIPES];
static portMUX_TYPE s_table = portMUX_INITIALIZER_UNLOCKED;
static esp_vfs_id_t s_vfs   = -1;

static const esp_vfs_fs_ops_t s_ops;

/* local is the pipe's index times two, plus 1 for the writing end. The pipe with a reference, for pipe_unref(). */
static pipe_t *pipe_ref(int local)
{
    if (local < 0 || local >= 2 * PIPES) {
        return NULL;
    }
    portENTER_CRITICAL(&s_table);
    pipe_t *const p = s_pipes[local / 2];
    if (p != NULL) {
        p->refs++;
    }
    portEXIT_CRITICAL(&s_table);
    return p;
}

static void pipe_unref(pipe_t *p)
{
    portENTER_CRITICAL(&s_table);
    const bool last = --p->refs == 0;
    if (last) {
        s_pipes[p->index] = NULL;
    }
    portEXIT_CRITICAL(&s_table);
    if (last) {
        vSemaphoreDelete(p->lock);
        heap_caps_free(p->buf);
        free(p);
    }
}

/* Killed only outside these, so no pipe is left locked: the desktop writes to an app's. */
static void pipe_lock(pipe_t *p)
{
    espix_proc_nokill_enter();
    xSemaphoreTake(p->lock, portMAX_DELAY);
}

static void pipe_unlock(pipe_t *p)
{
    xSemaphoreGive(p->lock);
    espix_proc_nokill_leave();
}

static uint32_t used_locked(const pipe_t *p)
{
    return p->wr - p->rd;
}

/* n bytes between the ring at pos and buf, in at most two pieces. */
static void ring_copy(pipe_t *p, uint32_t pos, uint8_t *buf, size_t n, bool in)
{
    const size_t at = pos % PIPE_SIZE, first = MIN(n, PIPE_SIZE - at);
    if (in) {
        memcpy(p->buf + at, buf, first);
        memcpy(p->buf, buf + first, n - first);
    } else {
        memcpy(buf, p->buf + at, first);
        memcpy(buf + first, p->buf, n - first);
    }
}

static void wake_locked(pipe_t *p)
{
    for (int i = 0; i < WAITERS; i++) {
        if (p->waiters[i] != NULL) {
            xTaskNotifyGiveIndexed(p->waiters[i], ESPIX_NOTIFY_SIG_IDX);
        }
    }
    for (sel_t *s = p->selects; s != NULL; s = s->next_in_pipe) {
        esp_vfs_select_triggered(s->sem);
    }
}

static void waiter_set_locked(pipe_t *p, TaskHandle_t task, bool on)
{
    for (int i = 0; i < WAITERS; i++) {
        if (on ? p->waiters[i] == NULL : p->waiters[i] == task) {
            p->waiters[i] = on ? task : NULL;
            return;
        }
    }
}

/* Until something changes, or a signal is due: -EINTR then. */
static int wait_change(pipe_t *p)
{
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    waiter_set_locked(p, self, true);
    pipe_unlock(p);
    const int r = espix_sigcheck_io() ? -EINTR : 0;
    if (r == 0) {
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, pdMS_TO_TICKS(1000));
    }
    pipe_lock(p);
    waiter_set_locked(p, self, false);
    return r;
}

esp_err_t espix_pipe_init(void)
{
    if (s_vfs >= 0) {
        return ESP_OK;
    }
    const esp_err_t err = esp_vfs_register_fs_with_id(&s_ops, ESP_VFS_FLAG_STATIC | ESP_VFS_FLAG_CONTEXT_PTR, NULL,
                                                      &s_vfs);
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "could not register the pipe driver: %s", esp_err_to_name(err));
    }
    return err;
}

/* A pipe with no end open yet and one reference, the caller's; NULL with errno. */
static pipe_t *pipe_new(void)
{
    pipe_t *const p = calloc(1, sizeof(*p));
    if (p == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    p->index = -1;
    p->buf   = heap_caps_malloc(PIPE_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    p->lock  = xSemaphoreCreateMutex();
    if (p->buf != NULL && p->lock != NULL) {
        portENTER_CRITICAL(&s_table);
        for (int i = 0; i < PIPES; i++) {
            if (s_pipes[i] == NULL) {
                s_pipes[i] = p;
                p->index   = i;
                p->refs    = 1;
                break;
            }
        }
        portEXIT_CRITICAL(&s_table);
        if (p->index >= 0) {
            return p;
        }
        errno = ENFILE;
    } else {
        errno = ENOMEM;
    }
    if (p->lock != NULL) {
        vSemaphoreDelete(p->lock);
    }
    heap_caps_free(p->buf);
    free(p);
    return NULL;
}

/* A descriptor for one end, 1 the writing one, holding a reference; -1 with errno. */
static int end_open(pipe_t *p, int end)
{
    int fd;
    (void)pipe_ref(2 * p->index);
    pipe_lock(p);
    p->ends[end]++;
    pipe_unlock(p);
    if (esp_vfs_register_fd_with_local_fd(s_vfs, 2 * p->index + end, false, &fd) == ESP_OK) {
        return fd;
    }
    pipe_lock(p);
    p->ends[end]--;
    pipe_unlock(p);
    pipe_unref(p);
    errno = EMFILE;
    return -1;
}

int espix_pipe(int fds[2], int flags)
{
    if (s_vfs < 0) {
        errno = ENOSYS;
        return -1;
    }
    pipe_t *const p = pipe_new();
    if (p == NULL) {
        return -1;
    }
    p->nonblock[0] = p->nonblock[1] = (flags & O_NONBLOCK) != 0;
    fds[0] = end_open(p, 0);
    fds[1] = (fds[0] >= 0) ? end_open(p, 1) : -1;
    if (fds[0] >= 0 && fds[1] < 0) {
        close(fds[0]);
        errno = EMFILE;
    }
    pipe_unref(p);
    return (fds[1] >= 0) ? 0 : -1;
}

/* The local end behind descriptor fd, or -1 when it is not a pipe's. */
static int local_of(int fd)
{
    if (s_vfs < 0) {
        return -1;
    }
    const void *const vfs = get_vfs_for_fd(fd);
    return (vfs != NULL && vfs == get_vfs_for_index(s_vfs)) ? get_local_fd(vfs, fd) : -1;
}

bool espix_pipe_is(int fd)
{
    return local_of(fd) >= 0;
}

int espix_pipe_dup(int fd)
{
    const int local = local_of(fd);
    pipe_t *const p = pipe_ref(local);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    const int nfd = end_open(p, local & 1);
    pipe_unref(p);
    return nfd;
}

/* ------------------------------------------------------------------ */
/* The VFS driver                                                      */
/* ------------------------------------------------------------------ */

static ssize_t vfs_read(void *ctx, int local, void *buf, size_t len)
{
    (void)ctx;
    pipe_t *const p = (local & 1) ? NULL : pipe_ref(local);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    int r = 0;
    pipe_lock(p);
    while (len > 0 && r == 0 && used_locked(p) == 0 && p->ends[1] > 0) {
        r = p->nonblock[0] ? -EAGAIN : wait_change(p);
    }
    const size_t n = (r == 0) ? MIN(len, (size_t)used_locked(p)) : 0;
    if (n > 0) {
        ring_copy(p, p->rd, buf, n, false);
        p->rd += n;
        wake_locked(p);
    }
    pipe_unlock(p);
    pipe_unref(p);
    if (r != 0) {
        errno = -r;
        return -1;
    }
    return (ssize_t)n;
}

static ssize_t vfs_write(void *ctx, int local, const void *buf, size_t len)
{
    (void)ctx;
    pipe_t *const p = (local & 1) ? pipe_ref(local) : NULL;
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    size_t done = 0;
    int r = 0;
    pipe_lock(p);
    while (done < len && r == 0) {
        const size_t room = PIPE_SIZE - used_locked(p);
        /* A small write goes in whole or not at all. */
        const size_t need = (len <= PIPE_ATOMIC) ? len : 1;
        if (p->ends[0] == 0) {
            r = -EPIPE;
        } else if (room < need) {
            r = p->nonblock[1] ? -EAGAIN : wait_change(p);
        } else {
            const size_t n = MIN(len - done, room);
            ring_copy(p, p->wr, (uint8_t *)buf + done, n, true);
            p->wr += n;
            done  += n;
            wake_locked(p);
        }
    }
    pipe_unlock(p);
    pipe_unref(p);
    if (done == 0 && r != 0) {
        errno = -r;
        return -1;
    }
    return (ssize_t)done;
}

static void end_close(pipe_t *p, int end)
{
    pipe_lock(p);
    p->ends[end]--;
    wake_locked(p);
    pipe_unlock(p);
    pipe_unref(p);
}

static int vfs_close(void *ctx, int local)
{
    (void)ctx;
    pipe_t *const p = pipe_ref(local);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    end_close(p, local & 1);
    pipe_unref(p);
    return 0;
}

static int vfs_fstat(void *ctx, int local, struct stat *st)
{
    (void)ctx;
    (void)local;
    memset(st, 0, sizeof(*st));
    st->st_mode    = S_IFIFO | 0600;
    st->st_nlink   = 1;
    st->st_blksize = PIPE_ATOMIC;
    return 0;
}

static int vfs_fcntl(void *ctx, int local, int cmd, int arg)
{
    (void)ctx;
    pipe_t *const p = pipe_ref(local);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    int r = 0;
    if (cmd == F_GETFL) {
        r = ((local & 1) ? O_WRONLY : O_RDONLY) | (p->nonblock[local & 1] ? O_NONBLOCK : 0);
    } else if (cmd == F_SETFL) {
        p->nonblock[local & 1] = (arg & O_NONBLOCK) != 0;
    } else {
        errno = EINVAL;
        r = -1;
    }
    pipe_unref(p);
    return r;
}

static int vfs_ioctl(void *ctx, int local, int cmd, va_list args)
{
    (void)ctx;
    pipe_t *const p = pipe_ref(local);
    int *const arg = va_arg(args, int *);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    int r = 0;
    if ((unsigned)cmd == (unsigned)FIONREAD) {
        pipe_lock(p);
        *arg = (local & 1) ? 0 : (int)used_locked(p);
        pipe_unlock(p);
    } else if ((unsigned)cmd == (unsigned)FIONBIO) {
        p->nonblock[local & 1] = *arg != 0;
    } else {
        errno = ENOTTY;
        r = -1;
    }
    pipe_unref(p);
    return r;
}

/* Readable with data or no writer left; writable with room or no reader left (the write then fails). */
static bool ready_locked(const pipe_t *p, int local)
{
    return (local & 1) ? (PIPE_SIZE - used_locked(p) >= PIPE_ATOMIC || p->ends[0] == 0)
                       : (used_locked(p) > 0 || p->ends[1] == 0);
}

short espix_pipe_events(int fd)
{
    const int local = local_of(fd);
    pipe_t *const p = pipe_ref(local);
    if (p == NULL) {
        return POLLNVAL;
    }
    pipe_lock(p);
    const bool gone = p->ends[!(local & 1)] == 0;
    const short ev = (local & 1) ? (ready_locked(p, local) ? POLLOUT : 0) | (gone ? POLLERR : 0)
                                 : ((used_locked(p) > 0) ? POLLIN | POLLRDNORM : 0) | (gone ? POLLHUP : 0);
    pipe_unlock(p);
    pipe_unref(p);
    return ev;
}

static esp_err_t vfs_start_select(int nfds, fd_set *rd, fd_set *wr, fd_set *er, esp_vfs_select_sem_t sem,
                                  void **end_args)
{
    sel_t *list = NULL;
    bool trigger = false;
    /* The sets hold the driver's own numbers. */
    for (int local = 0; local < MIN(nfds, 2 * PIPES); local++) {
        if (!(FD_ISSET(local, rd) || FD_ISSET(local, wr) || FD_ISSET(local, er))) {
            continue;
        }
        FD_CLR(local, er);
        FD_CLR(local, (local & 1) ? rd : wr);
        pipe_t *const p = pipe_ref(local);
        if (p == NULL) {
            continue;
        }
        sel_t *const s = calloc(1, sizeof(*s));
        if (s == NULL) {
            pipe_unref(p);
            *end_args = list;
            return ESP_ERR_NO_MEM;
        }
        fd_set *const set = (local & 1) ? wr : rd;
        *s = (sel_t){ .pipe = p, .local = local, .sem = sem, .set = FD_ISSET(local, set) ? set : NULL };
        pipe_lock(p);
        if (s->set != NULL) {
            if (ready_locked(p, local)) {
                trigger = true;
            } else {
                FD_CLR(local, set);
            }
        }
        s->next_in_pipe = p->selects;
        p->selects = s;
        pipe_unlock(p);
        s->next_in_call = list;
        list = s;
    }
    *end_args = list;
    if (trigger) {
        esp_vfs_select_triggered(sem);
    }
    return ESP_OK;
}

static esp_err_t vfs_end_select(void *end_args)
{
    for (sel_t *s = end_args, *next; s != NULL; s = next) {
        next = s->next_in_call;
        pipe_t *const p = s->pipe;
        pipe_lock(p);
        if (s->set != NULL && ready_locked(p, s->local)) {
            FD_SET(s->local, s->set);
        }
        for (sel_t **pp = &p->selects; *pp != NULL; pp = &(*pp)->next_in_pipe) {
            if (*pp == s) {
                *pp = s->next_in_pipe;
                break;
            }
        }
        pipe_unlock(p);
        pipe_unref(p);
        free(s);
    }
    return ESP_OK;
}

static const esp_vfs_select_ops_t s_select = {
    .start_select = vfs_start_select,
    .end_select   = vfs_end_select,
};

static const esp_vfs_fs_ops_t s_ops = {
    .write_p = vfs_write,
    .read_p  = vfs_read,
    .close_p = vfs_close,
    .fstat_p = vfs_fstat,
    .fcntl_p = vfs_fcntl,
    .ioctl_p = vfs_ioctl,
    .select  = &s_select,
};

/* ------------------------------------------------------------------ */
/* The kernel's writing end                                            */
/* ------------------------------------------------------------------ */

/* The pipe at *at, held; NULL once espix_kpipe_close() has taken it. */
static pipe_t *kpipe_ref(espix_pipe_t *const *at)
{
    portENTER_CRITICAL(&s_table);
    pipe_t *const p = *at;
    if (p != NULL) {
        p->refs++;
    }
    portEXIT_CRITICAL(&s_table);
    return p;
}

static pipe_t *kpipe_swap(espix_pipe_t **at, pipe_t *p)
{
    portENTER_CRITICAL(&s_table);
    pipe_t *const was = *at;
    *at = p;
    portEXIT_CRITICAL(&s_table);
    return was;
}

bool espix_kpipe_open(espix_pipe_t **at)
{
    pipe_t *const p = pipe_new();
    if (p == NULL) {
        return false;
    }
    p->ends[1]     = 1;
    p->nonblock[0] = true;
    (void)kpipe_swap(at, p);
    return true;
}

void espix_kpipe_close(espix_pipe_t **at)
{
    pipe_t *const p = kpipe_swap(at, NULL);
    if (p != NULL) {
        end_close(p, 1);
    }
}

int espix_kpipe_fd(espix_pipe_t *const *at)
{
    pipe_t *const p = kpipe_ref(at);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    const int fd = end_open(p, 0);
    pipe_unref(p);
    return fd;
}

bool espix_kpipe_put(espix_pipe_t *const *at, const void *rec, size_t len, uint32_t *end)
{
    pipe_t *const p = kpipe_ref(at);
    if (p == NULL) {
        return false;
    }
    pipe_lock(p);
    const bool fits = PIPE_SIZE - used_locked(p) >= len;
    if (fits) {
        ring_copy(p, p->wr, (uint8_t *)rec, len, true);
        p->wr += len;
        wake_locked(p);
    }
    if (end != NULL) {
        *end = p->wr;
    }
    pipe_unlock(p);
    pipe_unref(p);
    return fits;
}

bool espix_kpipe_get(espix_pipe_t *const *at, void *rec, size_t len)
{
    pipe_t *const p = kpipe_ref(at);
    if (p == NULL) {
        return false;
    }
    pipe_lock(p);
    const bool there = used_locked(p) >= len;
    if (there) {
        ring_copy(p, p->rd, rec, len, false);
        p->rd += len;
    }
    pipe_unlock(p);
    pipe_unref(p);
    return there;
}

bool espix_kpipe_read_to(espix_pipe_t *const *at, uint32_t end)
{
    pipe_t *const p = kpipe_ref(at);
    if (p == NULL) {
        return true;
    }
    pipe_lock(p);
    const bool read = (int32_t)(p->rd - end) >= 0;
    pipe_unlock(p);
    pipe_unref(p);
    return read;
}
