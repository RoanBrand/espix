/*
 * Pipes: a ring between VFS descriptors that read and descriptors that write, for M-mode and U-mode apps
 * alike. A read waits for data or the last writer's close (the end), a write for room or the last reader's
 * close (EPIPE); either wait ends early for a signal, as a terminal's read does. Writes of PIPE_BUF or less
 * are never interleaved with another's.
 *
 * A named pipe is a file whose number a pipe has while anybody has it open (espix_fs_mknod()). open() does not
 * give one to kernel code that has not asked, so no server hangs on a user's. An app's waits there for the other
 * end (espix_fifo_wait()); a command's (espix_fopen()) at its first read or write, which its shell is not in.
 *
 * The kernel may hold a writing end itself (espix_kpipe_*), to hand an app a
 * stream of records it can poll beside its sockets: a window's events.
 */
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_vfs.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_proc_priv.h"

#define TAG "pipe"

#define OPENS       ESPIX_SIZE(96, 32)
#define PIPE_SIZE   ESPIX_SIZE(4096, 2048)
#define PIPE_ATOMIC 512     /* PIPE_BUF */
#define WAITERS     8

#ifndef FIONREAD
#define FIONREAD 0x4004667f
#define FIONBIO  0x8004667e
#endif

/* IDF's reverse lookup, as espix_fs/vfs.c declares it: which driver a descriptor is, and its local number. */
const void *get_vfs_for_fd(int fd);
const void *get_vfs_for_index(int index);
int get_local_fd(const void *vfs, int fd);

enum { RD, WR };                        /* the ends; an open has a bit for each it is of */
enum { NONBLOCK = 1, MEET = 2, LATE = 4 };      /* of an open: to fail with nobody at the other end, or wait for it later */

typedef struct espix_pipe pipe_t;

/* An open: what descriptors made from one another share. */
typedef struct {
    pipe_t  *pipe;                      /* held; NULL while this is free */
    uint8_t  refs;                      /* descriptors */
    uint8_t  ends;
    bool     nonblock, late;
    uint32_t came;                      /* the other end's `came` it has yet to see change, to have had company */
} open_t;

typedef struct sel {
    pipe_t              *pipe;          /* held */
    int                  local;
    open_t               o;
    esp_vfs_select_sem_t sem;
    fd_set              *sets[2];       /* the ones asked about, or NULL */
    struct sel          *next_in_pipe;
    struct sel          *next_in_call;
} sel_t;

struct espix_pipe {
    int               refs;             /* under s_table: each open, select and call under way */
    SemaphoreHandle_t lock;
    uint32_t          rd, wr;           /* free-running; used = wr - rd */
    uint32_t          changes;          /* counted, so a wait sees that one came before it slept */
    uint32_t          came[2];          /* opens of each end so far */
    uint8_t           ends[2];          /* and now */
    TaskHandle_t      waiters[WAITERS];
    sel_t            *selects;
    uint64_t          name;             /* the number of a named pipe's file, 0 without one */
    struct stat       st;
    char              path[ESPIX_PATH_MAX];     /* it was first opened by */
    uint8_t           buf[PIPE_SIZE];
};

static EXT_RAM_BSS_ATTR open_t s_opens[OPENS];      /* a descriptor's local number is an index here */
static portMUX_TYPE s_table = portMUX_INITIALIZER_UNLOCKED;
static esp_vfs_id_t s_vfs   = -1;

static const esp_vfs_fs_ops_t s_ops;

/* The open's pipe with a reference, for pipe_unref(), and the open as it is now; NULL with EBADF. */
static pipe_t *pipe_ref(int local, open_t *o)
{
    *o = (open_t){ 0 };
    if (local >= 0 && local < OPENS) {
        portENTER_CRITICAL(&s_table);
        *o = s_opens[local];
        if (o->pipe != NULL) {
            o->pipe->refs++;
        }
        portEXIT_CRITICAL(&s_table);
    }
    if (o->pipe == NULL) {
        errno = EBADF;
    }
    return o->pipe;
}

static void pipe_unref(pipe_t *p)
{
    portENTER_CRITICAL(&s_table);
    const bool last = --p->refs == 0;
    portEXIT_CRITICAL(&s_table);
    if (last) {
        vSemaphoreDelete(p->lock);
        heap_caps_free(p);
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
    p->changes++;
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

/*
 * Until something has changed since `seen`, or a signal is due: 0, EINTR or EBADF. The caller holds nothing of the
 * pipe, for a handler may run here on the S3, and not come back.
 */
static int wait_change(int local, uint32_t seen)
{
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    open_t o;
    if (espix_sigcheck_io()) {
        return EINTR;
    }
    pipe_t *const p = pipe_ref(local, &o);
    if (p == NULL) {
        return EBADF;
    }
    pipe_lock(p);
    if (p->changes == seen) {
        waiter_set_locked(p, self, true);
        pipe_unlock(p);
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, pdMS_TO_TICKS(1000));
        pipe_lock(p);
        waiter_set_locked(p, self, false);
    }
    pipe_unlock(p);
    pipe_unref(p);
    return 0;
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

/* A pipe nobody has open yet and one reference, the caller's; NULL with errno. */
static pipe_t *pipe_new(void)
{
    static uint32_t s_no;
    pipe_t *const p = espix_malloc(sizeof(*p));
    if (p != NULL) {
        memset(p, 0, offsetof(pipe_t, buf));
        p->refs = 1;
        p->lock = xSemaphoreCreateMutex();
        p->st   = (struct stat){ .st_mode = S_IFIFO | 0600, .st_nlink = 1, .st_blksize = PIPE_ATOMIC };
        espix_fs_set_ino(&p->st, __atomic_add_fetch(&s_no, 1, __ATOMIC_RELAXED));
    }
    if (p == NULL || p->lock == NULL) {
        heap_caps_free(p);
        errno = ENOMEM;
        return NULL;
    }
    return p;
}

static void ends_count_locked(pipe_t *p, uint8_t ends, int by)
{
    for (int e = RD; e <= WR; e++) {
        if (ends & (1u << e)) {
            p->ends[e] += by;
            p->came[e] += by > 0;
        }
    }
    wake_locked(p);
}

/* One descriptor fewer; the open goes with its last. */
static int open_drop(int local)
{
    open_t o = { 0 };
    portENTER_CRITICAL(&s_table);
    open_t *const at = (local >= 0 && local < OPENS) ? &s_opens[local] : NULL;
    const bool good = at != NULL && at->pipe != NULL;
    if (good && --at->refs == 0) {
        o = *at;
        *at = (open_t){ 0 };
    }
    portEXIT_CRITICAL(&s_table);
    if (!good) {
        errno = EBADF;
        return -1;
    }
    if (o.pipe != NULL) {
        pipe_lock(o.pipe);
        ends_count_locked(o.pipe, o.ends, -1);
        pipe_unlock(o.pipe);
        pipe_unref(o.pipe);
    }
    return 0;
}

/* A descriptor for the open, which counts it already; -1 with errno, and one fewer. */
static int fd_for(int local)
{
    int fd;
    if (esp_vfs_register_fd_with_local_fd(s_vfs, local, false, &fd) == ESP_OK) {
        return fd;
    }
    (void)open_drop(local);
    errno = EMFILE;
    return -1;
}

/*
 * An open of p, or of the pipe that has its name already. -1 with errno: ENXIO with MEET and nobody there.
 */
static int pipe_open(pipe_t *p, uint8_t ends, int how)
{
    int local = -1;
    portENTER_CRITICAL(&s_table);
    for (int i = 0; i < OPENS && p->name != 0; i++) {
        if (s_opens[i].pipe != NULL && s_opens[i].pipe->name == p->name) {
            p = s_opens[i].pipe;
            break;
        }
    }
    for (int i = 0; i < OPENS && local < 0; i++) {
        if (s_opens[i].pipe == NULL) {
            s_opens[i] = (open_t){ .pipe = p, .refs = 1, .nonblock = how & NONBLOCK, .late = how & LATE };
            p->refs++;
            local = i;
        }
    }
    portEXIT_CRITICAL(&s_table);
    if (local < 0) {
        errno = ENFILE;
        return -1;
    }
    const int other = (ends & (1u << RD)) ? WR : RD;
    pipe_lock(p);
    const bool alone = p->ends[other] == 0;
    if (!(how & MEET) || !alone) {
        portENTER_CRITICAL(&s_table);
        s_opens[local].ends = ends;
        s_opens[local].came = p->came[other] - !alone;
        portEXIT_CRITICAL(&s_table);
        ends_count_locked(p, ends, 1);
    }
    pipe_unlock(p);
    if ((how & MEET) && alone) {
        (void)open_drop(local);
        errno = ENXIO;
        return -1;
    }
    return fd_for(local);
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
    const int how = (flags & O_NONBLOCK) ? NONBLOCK : 0;
    fds[0] = pipe_open(p, 1u << RD, how);
    fds[1] = (fds[0] >= 0) ? pipe_open(p, 1u << WR, how) : -1;
    if (fds[0] >= 0 && fds[1] < 0) {
        const int why = errno;
        close(fds[0]);
        errno = why;
    }
    pipe_unref(p);
    return (fds[1] >= 0) ? 0 : -1;
}

/* The open behind descriptor fd, or -1 when it is not a pipe's. */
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
    portENTER_CRITICAL(&s_table);
    const bool good = local >= 0 && local < OPENS && s_opens[local].pipe != NULL;
    if (good) {
        s_opens[local].refs++;
    }
    portEXIT_CRITICAL(&s_table);
    if (!good) {
        errno = EBADF;
        return -1;
    }
    return fd_for(local);
}

void espix_pipe_name(int fd, char *out, size_t len)
{
    open_t o;
    pipe_t *const p = pipe_ref(local_of(fd), &o);
    out[0] = '\0';
    if (p != NULL) {
        if (p->path[0] != '\0') {
            strlcpy(out, p->path, len);
        } else {
            snprintf(out, len, "pipe:[%u]", (unsigned)espix_fs_ino(&p->st));
        }
        pipe_unref(p);
    }
}

/* ------------------------------------------------------------------ */
/* Named pipes                                                         */
/* ------------------------------------------------------------------ */

int espix_mkfifo(const char *path, mode_t mode)
{
    uint64_t name;
    if (espix_fs_mknod(path, S_IFIFO | (mode & 07777), &name) != 0) {
        return -1;
    }
    /* ext gives a removed file's number to a new one: a pipe still open by it is not this one's. */
    portENTER_CRITICAL(&s_table);
    for (int i = 0; i < OPENS; i++) {
        if (s_opens[i].pipe != NULL && s_opens[i].pipe->name == name) {
            s_opens[i].pipe->name = 0;
        }
    }
    portEXIT_CRITICAL(&s_table);
    return 0;
}

static int fifo_open(const char *path, int flags, int how)
{
    struct stat st;
    uint64_t    name;
    if (espix_fs_fifo(path, flags, &st, &name) != 0) {
        return -1;
    }
    pipe_t *const p = pipe_new();
    if (p == NULL) {
        return -1;
    }
    p->name = name;
    p->st   = st;
    strlcpy(p->path, path, sizeof(p->path));
    const int     acc  = flags & O_ACCMODE;
    const uint8_t ends = (acc == O_RDWR) ? (1u << RD) | (1u << WR) : (acc == O_WRONLY) ? 1u << WR : 1u << RD;
    const int     fd   = pipe_open(p, ends, how);
    pipe_unref(p);
    return fd;
}

int espix_fifo_open(const char *path, int flags)
{
    return fifo_open(path, flags, !(flags & O_NONBLOCK) ? 0 : ((flags & O_ACCMODE) == O_WRONLY) ? NONBLOCK | MEET : NONBLOCK);
}

/* Whether anybody has been at the other end since the open, or is. */
static bool met_locked(const pipe_t *p, const open_t *o)
{
    const int other = (o->ends & (1u << RD)) ? WR : RD;
    return p->ends[other] > 0 || p->came[other] != o->came;
}

int espix_fifo_wait(int fd)
{
    const int local = local_of(fd);
    for (;;) {
        open_t o;
        pipe_t *const p = pipe_ref(local, &o);
        if (p == NULL) {
            return -1;
        }
        pipe_lock(p);
        const bool     met  = o.nonblock || met_locked(p, &o);
        const uint32_t seen = p->changes;
        pipe_unlock(p);
        pipe_unref(p);
        const int why = met ? 0 : wait_change(local, seen);
        if (met || why != 0) {
            errno = met ? errno : why;
            return met ? 0 : -1;
        }
    }
}

FILE *espix_fopen(const char *path, const char *mode)
{
    FILE *f = fopen(path, mode);
    if (f != NULL || errno != ENXIO) {
        return f;
    }
    const int fd = fifo_open(path, (mode[0] == 'r') ? O_RDONLY : O_WRONLY, LATE);
    f = (fd >= 0) ? fdopen(fd, mode) : NULL;
    if (f == NULL && fd >= 0) {
        close(fd);
        errno = ENOMEM;
    }
    return f;
}

/* ------------------------------------------------------------------ */
/* The VFS driver                                                      */
/* ------------------------------------------------------------------ */

static ssize_t vfs_read(void *ctx, int local, void *buf, size_t len)
{
    (void)ctx;
    for (;;) {
        open_t o;
        pipe_t *const p = pipe_ref(local, &o);
        if (p == NULL) {
            return -1;
        }
        const bool mine = (o.ends & (1u << RD)) != 0;
        pipe_lock(p);
        const size_t n = mine ? MIN(len, (size_t)used_locked(p)) : 0;
        if (n > 0) {
            ring_copy(p, p->rd, buf, n, false);
            p->rd += n;
            wake_locked(p);
        }
        const bool     more = mine && n == 0 && len > 0 && (p->ends[WR] > 0 || (o.late && !met_locked(p, &o)));
        const uint32_t seen = p->changes;
        pipe_unlock(p);
        pipe_unref(p);
        const int why = !mine ? EBADF : !more ? 0 : o.nonblock ? EAGAIN : wait_change(local, seen);
        if (why != 0) {
            errno = why;
            return -1;
        }
        if (!more) {
            return (ssize_t)n;
        }
    }
}

static ssize_t vfs_write(void *ctx, int local, const void *buf, size_t len)
{
    (void)ctx;
    size_t done = 0;
    int    why  = 0;
    while (why == 0) {
        open_t o;
        pipe_t *const p = pipe_ref(local, &o);
        if (p == NULL) {
            return -1;
        }
        pipe_lock(p);
        const size_t room = PIPE_SIZE - used_locked(p);
        /* A small write goes in whole or not at all. */
        const size_t need = (len <= PIPE_ATOMIC) ? len : 1;
        const bool   early = o.late && !met_locked(p, &o);
        const bool   full  = room < need || early;
        if (!(o.ends & (1u << WR))) {
            why = EBADF;
        } else if (p->ends[RD] == 0 && len > 0 && !early) {
            why = EPIPE;
        } else if (!full) {
            const size_t n = MIN(len - done, room);
            ring_copy(p, p->wr, (uint8_t *)buf + done, n, true);
            p->wr += n;
            done  += n;
            wake_locked(p);
        }
        const uint32_t seen = p->changes;
        pipe_unlock(p);
        pipe_unref(p);
        if (why == 0 && done == len) {
            break;
        }
        if (why == 0 && full) {
            why = o.nonblock ? EAGAIN : wait_change(local, seen);
        }
    }
    if (done == 0 && why != 0) {
        errno = why;
        return -1;
    }
    return (ssize_t)done;
}

static off_t vfs_lseek(void *ctx, int local, off_t to, int whence)
{
    (void)ctx, (void)local, (void)to, (void)whence;
    errno = ESPIPE;
    return -1;
}

static ssize_t vfs_pread(void *ctx, int local, void *buf, size_t len, off_t at)
{
    (void)buf, (void)len;
    return (ssize_t)vfs_lseek(ctx, local, at, SEEK_SET);
}

static ssize_t vfs_pwrite(void *ctx, int local, const void *buf, size_t len, off_t at)
{
    (void)buf, (void)len;
    return (ssize_t)vfs_lseek(ctx, local, at, SEEK_SET);
}

static int vfs_close(void *ctx, int local)
{
    (void)ctx;
    return open_drop(local);
}

static int vfs_fstat(void *ctx, int local, struct stat *st)
{
    (void)ctx;
    open_t o;
    pipe_t *const p = pipe_ref(local, &o);
    if (p == NULL) {
        return -1;
    }
    *st = p->st;
    pipe_unref(p);
    return 0;
}

static void nonblock_set(int local, bool on)
{
    portENTER_CRITICAL(&s_table);
    if (s_opens[local].pipe != NULL) {
        s_opens[local].nonblock = on;
    }
    portEXIT_CRITICAL(&s_table);
}

static int vfs_fcntl(void *ctx, int local, int cmd, int arg)
{
    (void)ctx;
    open_t o;
    pipe_t *const p = pipe_ref(local, &o);
    if (p == NULL) {
        return -1;
    }
    pipe_unref(p);
    if (cmd == F_GETFL) {
        const int acc = (o.ends == 1u << RD) ? O_RDONLY : (o.ends == 1u << WR) ? O_WRONLY : O_RDWR;
        return acc | (o.nonblock ? O_NONBLOCK : 0);
    }
    if (cmd == F_SETFL) {
        nonblock_set(local, (arg & O_NONBLOCK) != 0);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

static int vfs_ioctl(void *ctx, int local, int cmd, va_list args)
{
    (void)ctx;
    int *const arg = va_arg(args, int *);
    open_t o;
    pipe_t *const p = pipe_ref(local, &o);
    if (p == NULL) {
        return -1;
    }
    int r = 0;
    if ((unsigned)cmd == (unsigned)FIONREAD) {
        pipe_lock(p);
        *arg = (int)used_locked(p);
        pipe_unlock(p);
    } else if ((unsigned)cmd == (unsigned)FIONBIO) {
        nonblock_set(local, *arg != 0);
    } else {
        errno = ENOTTY;
        r = -1;
    }
    pipe_unref(p);
    return r;
}

/* What poll() says. A named pipe's reader is not told of a hang-up before a writer has come. */
static short events_locked(const pipe_t *p, const open_t *o)
{
    short ev = 0;
    if (o->ends & (1u << RD)) {
        ev |= (used_locked(p) > 0) ? POLLIN | POLLRDNORM : 0;
        ev |= (p->ends[WR] == 0 && p->came[WR] != o->came) ? POLLHUP : 0;
    }
    if (o->ends & (1u << WR)) {
        ev |= (p->ends[RD] == 0) ? POLLOUT | POLLERR : (PIPE_SIZE - used_locked(p) >= PIPE_ATOMIC) ? POLLOUT : 0;
    }
    return ev;
}

short espix_pipe_events(int fd)
{
    open_t o;
    pipe_t *const p = pipe_ref(local_of(fd), &o);
    if (p == NULL) {
        return POLLNVAL;
    }
    pipe_lock(p);
    const short ev = events_locked(p, &o);
    pipe_unlock(p);
    pipe_unref(p);
    return ev;
}

static bool ready_locked(const pipe_t *p, const open_t *o, int end)
{
    return (events_locked(p, o) & ((end == RD) ? POLLIN | POLLHUP : POLLOUT)) != 0;
}

static esp_err_t vfs_start_select(int nfds, fd_set *rd, fd_set *wr, fd_set *er, esp_vfs_select_sem_t sem,
                                  void **end_args)
{
    fd_set *const sets[2] = { rd, wr };
    sel_t *list = NULL;
    bool trigger = false;
    /* The sets hold the driver's own numbers. */
    for (int local = 0; local < MIN(nfds, OPENS); local++) {
        if (!(FD_ISSET(local, rd) || FD_ISSET(local, wr) || FD_ISSET(local, er))) {
            continue;
        }
        open_t o;
        pipe_t *const p = pipe_ref(local, &o);
        sel_t *const s = (p != NULL) ? calloc(1, sizeof(*s)) : NULL;
        if (p != NULL && s == NULL) {
            pipe_unref(p);
            *end_args = list;
            return ESP_ERR_NO_MEM;
        }
        FD_CLR(local, er);
        if (p == NULL) {
            FD_CLR(local, rd);
            FD_CLR(local, wr);
            continue;
        }
        *s = (sel_t){ .pipe = p, .local = local, .o = o, .sem = sem };
        pipe_lock(p);
        for (int e = RD; e <= WR; e++) {
            if (FD_ISSET(local, sets[e]) && (o.ends & (1u << e))) {
                s->sets[e] = sets[e];
            }
            if (s->sets[e] != NULL && ready_locked(p, &o, e)) {
                trigger = true;
            } else {
                FD_CLR(local, sets[e]);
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
        for (int e = RD; e <= WR; e++) {
            if (s->sets[e] != NULL && ready_locked(p, &s->o, e)) {
                FD_SET(s->local, s->sets[e]);
            }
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
    .write_p  = vfs_write,
    .read_p   = vfs_read,
    .lseek_p  = vfs_lseek,
    .pread_p  = vfs_pread,
    .pwrite_p = vfs_pwrite,
    .close_p  = vfs_close,
    .fstat_p  = vfs_fstat,
    .fcntl_p  = vfs_fcntl,
    .ioctl_p  = vfs_ioctl,
    .select   = &s_select,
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
    p->ends[WR] = p->came[WR] = 1;
    (void)kpipe_swap(at, p);
    return true;
}

void espix_kpipe_close(espix_pipe_t **at)
{
    pipe_t *const p = kpipe_swap(at, NULL);
    if (p != NULL) {
        pipe_lock(p);
        ends_count_locked(p, 1u << WR, -1);
        pipe_unlock(p);
        pipe_unref(p);
    }
}

int espix_kpipe_fd(espix_pipe_t *const *at)
{
    pipe_t *const p = kpipe_ref(at);
    if (p == NULL) {
        errno = EBADF;
        return -1;
    }
    const int fd = pipe_open(p, 1u << RD, NONBLOCK);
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
