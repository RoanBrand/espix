/*
 * The syscalls (docs/USER-MODE.md): each checks the app's pointers and descriptors,
 * then calls the kernel's function for it. A U-mode app makes them by ecall; an app
 * without an address space calls espix_posix_syscall(). What crosses has Linux's
 * values (linux_abi.h); the handlers return the kernel's errno, converted on the way out.
 */
#include "sdkconfig.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "espix_fs.h"
#include "espix_mem.h"
#include "espix_time.h"
#include "espix_kernel.h"
#include "espix_mount.h"
#include "espix_proc.h"
#include "espix_syscall.h"
#include "espix_tty.h"
#include "espix_posix.h"
#include "linux_abi.h"
#include "umode_sys.h"

#if CONFIG_ESPIX_UMODE
#include "espix_umode.h"
_Static_assert(offsetof(RvExcFrame, a5) - offsetof(RvExcFrame, a0) == 5 * sizeof(uint32_t), "a0-a5 in order");
#endif

#define PG 4096u

typedef int32_t (*um_sys_fn)(um_call_t *c);

/* ------------------------------------------------------------------ */
/* Descriptors                                                         */
/* ------------------------------------------------------------------ */

void espix_um_fds_init(espix_um_proc_t *p)
{
    for (int fd = 0; fd < 3; fd++) {
        p->fds[fd] = (espix_um_fd_t){ .kind = ESPIX_UM_FD_STD, .std = fd };
    }
}

espix_um_fd_t *um_fd_get(espix_um_proc_t *p, uint32_t fd)
{
    return (fd < ESPIX_UM_FDS && p->fds[fd].kind != ESPIX_UM_FD_FREE) ? &p->fds[fd] : NULL;
}

/* The process's threads share the table. */
int um_fd_install(espix_um_proc_t *p, const espix_um_fd_t *e, uint32_t from)
{
    int n = -EMFILE;
    xSemaphoreTake(p->lock, portMAX_DELAY);
    for (uint32_t fd = from; fd < ESPIX_UM_FDS; fd++) {
        if (p->fds[fd].kind == ESPIX_UM_FD_FREE) {
            p->fds[fd] = *e;
            n = (int)fd;
            break;
        }
    }
    xSemaphoreGive(p->lock);
    return n;
}

/* Number n's entry out of the table, to release outside the lock. */
static espix_um_fd_t fd_take(espix_um_proc_t *p, uint32_t n)
{
    xSemaphoreTake(p->lock, portMAX_DELAY);
    const espix_um_fd_t e = p->fds[n];
    p->fds[n] = (espix_um_fd_t){ 0 };
    xSemaphoreGive(p->lock);
    return e;
}

/* A file entry for kfd, its sharing count at one; kfd is closed if there is no room for the count. */
static int32_t file_entry(int kfd, bool cloexec, espix_um_fd_t *e)
{
    *e = (espix_um_fd_t){ .kind = ESPIX_UM_FD_FILE, .cloexec = cloexec, .kfd = kfd, .refs = malloc(sizeof(int)) };
    if (e->refs == NULL) {
        close(kfd);
        *e = (espix_um_fd_t){ 0 };
        return -ENOMEM;
    }
    *e->refs = 1;
    return 0;
}

void espix_um_fds_redirect(espix_um_proc_t *p, espix_proc_app_t *app)
{
    for (int fd = 0; fd < 3; fd++) {
        if (app->std_kfd[fd] != 0) {
            (void)file_entry(app->std_kfd[fd] - 1, false, &p->fds[fd]);
            app->std_kfd[fd] = 0;
        }
    }
    if (app->err_to_out) {
        p->fds[2].std = 1;
    }
}

int um_fd_release(espix_um_fd_t *e)
{
    int r = 0;
    if (e->kind == ESPIX_UM_FD_FILE) {
        if (__atomic_sub_fetch(e->refs, 1, __ATOMIC_ACQ_REL) == 0) {
            r = um_kret(close(e->kfd));
            free(e->refs);
        }
    } else if (e->kind == ESPIX_UM_FD_DIR) {
        r = um_kret(closedir(e->dir));
        free(e->dir_path);
    } else if (e->kind == ESPIX_UM_FD_SOCK) {
        r = um_sock_close(e->sock);
    } else if (e->kind == ESPIX_UM_FD_STD && e->tty != NULL) {
        espix_tty_put(e->tty);
    }
    *e = (espix_um_fd_t){ 0 };
    return r;
}

int32_t um_fd_add(espix_um_proc_t *p, int kfd, bool cloexec)
{
    espix_um_fd_t e;
    int32_t n = file_entry(kfd, cloexec, &e);
    if (n == 0 && (n = um_fd_install(p, &e, 0)) < 0) {
        um_fd_release(&e);
    }
    return n;
}

/* One of p's own descriptors closes, and with it goes every lock p holds on the file. */
static int fd_shut(espix_um_proc_t *p, espix_um_fd_t *e)
{
    if (e->kind == ESPIX_UM_FD_FILE) {
        espix_fs_lock_gone(e->kfd, p);
    }
    return um_fd_release(e);
}

int um_fd_close(espix_um_proc_t *p, uint32_t fd)
{
    if (um_fd_get(p, fd) == NULL) {
        return -EBADF;
    }
    espix_um_fd_t e = fd_take(p, fd);
    return fd_shut(p, &e);
}

/* The session's stream behind std descriptor i: the process's own, or the console's, never one routed back through the table. */
FILE *um_std_stream(const um_call_t *c, int i)
{
    FILE *const own = c->t->slot->own_std[i];
    return (own != NULL) ? own : (i == 0) ? stdin : (i == 1) ? stdout : stderr;
}

static int32_t um_sys_read(um_call_t *c);
static int32_t um_sys_write(um_call_t *c);

/* Descriptor fd's read or write for the process's routed stdio, outside the dispatcher: no delivery point inside a FILE's lock. */
int32_t espix_posix_rw(espix_um_thread_t *t, int fd, void *buf, size_t len, bool out)
{
    const uint32_t a[3] = { (uint32_t)fd, (uint32_t)buf, (uint32_t)len };
    um_call_t c = { .t = t, .p = t->proc, .f = NULL, .a = a };
    return out ? um_sys_write(&c) : um_sys_read(&c);
}

void um_raise(um_call_t *c, int sig)
{
#if CONFIG_ESPIX_UMODE
    if (!um_nommu(c)) {
        (void)espix_um_raise(c->t, sig);
        return;
    }
#endif
    (void)espix_proc_signal(c->t->slot->info.pid, sig);
}

bool um_sig_due(const um_call_t *c)
{
    if (um_nommu(c)) {
        const espix_proc_slot_t *const s = c->t->slot;
        return (s->sig_pending & ~s->sig_blocked) != 0 || s->stop_requested;
    }
    return (c->t->sig_pending & ~c->t->sig_blocked) != 0;
}

void espix_um_fds_drop(espix_um_proc_t *p)
{
    for (int fd = 0; fd < ESPIX_UM_FDS; fd++) {
        fd_shut(p, &p->fds[fd]);
    }
}

void espix_um_fds_cloexec(espix_um_proc_t *p)
{
    for (int fd = 0; fd < ESPIX_UM_FDS; fd++) {
        if (p->fds[fd].cloexec) {
            fd_shut(p, &p->fds[fd]);
        }
    }
}

void espix_um_close_fds(espix_proc_slot_t *slot)
{
    espix_um_thread_t *t = espix_posix_thread_of(slot);
    if (t == NULL) {
        return;
    }
    espix_um_fds_drop(t->proc);
    espix_um_objs_release(t->proc);
#if CONFIG_ESPIX_UMODE
    /* A vfork's child leaves its parent's mappings alone. */
    if (t->proc->vfork == NULL && t->proc->as != NULL) {
        espix_um_unmap_files(t->proc->as);
    }
#endif
}

/* A copy of e, sharing its file or socket as Linux's descriptors share an open file: no second kernel descriptor. */
static int32_t fd_dup(const espix_um_fd_t *e, espix_um_fd_t *d)
{
    *d = *e;
    d->cloexec = false;
    if (e->kind == ESPIX_UM_FD_SOCK) {
        __atomic_add_fetch(&e->sock->refs, 1, __ATOMIC_RELAXED);
    } else if (e->kind == ESPIX_UM_FD_FILE) {
        __atomic_add_fetch(e->refs, 1, __ATOMIC_RELAXED);
    } else if (e->kind == ESPIX_UM_FD_DIR) {
        return -EINVAL;
    } else if (e->tty != NULL) {
        (void)espix_tty_get(e->tty);
    }
    return 0;
}

int32_t um_fd_share(um_call_t *c, uint32_t fd, espix_um_fd_t *out)
{
    char path[ESPIX_PATH_MAX] = "";
    int32_t r = -EBADF;
    xSemaphoreTake(c->p->lock, portMAX_DELAY);
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    if (e != NULL && e->kind == ESPIX_UM_FD_DIR) {
        strlcpy(path, e->dir_path, sizeof(path));
    } else if (e != NULL && e->kind == ESPIX_UM_FD_STD) {
        /* A stream is this process's alone; what can be another's is the terminal behind it. */
        espix_tty_t *const tty = um_fd_tty(c->t->slot, e);
        r = (tty != NULL) ? 0 : -EINVAL;
        if (r == 0) {
            *out = (espix_um_fd_t){ .kind = ESPIX_UM_FD_STD, .std = ESPIX_UM_TTY, .tty = espix_tty_get(tty) };
        }
    } else if (e != NULL) {
        r = fd_dup(e, out);
        if (e->kind == ESPIX_UM_FD_FILE) {
            espix_fs_fd_disown(e->kfd);
        }
    }
    xSemaphoreGive(c->p->lock);
    if (path[0] != '\0') {
        /* A directory is opened again, so where each has read to is its own. */
        *out = (espix_um_fd_t){ .kind = ESPIX_UM_FD_DIR, .dir = opendir(path), .dir_path = strdup(path) };
        r = (out->dir != NULL && out->dir_path != NULL) ? 0 : (out->dir == NULL) ? -errno : -ENOMEM;
        if (r != 0) {
            free(out->dir_path);
            if (out->dir != NULL) {
                closedir(out->dir);
            }
        }
    }
    return r;
}

int32_t espix_um_fds_fork(espix_um_proc_t *from, espix_um_proc_t *to)
{
    int32_t r = 0;
    xSemaphoreTake(from->lock, portMAX_DELAY);
    for (int fd = 0; fd < ESPIX_UM_FDS && r == 0; fd++) {
        const espix_um_fd_t *e = &from->fds[fd];
        /* A directory stream stays its opener's. */
        if (e->kind == ESPIX_UM_FD_FREE || e->kind == ESPIX_UM_FD_DIR) {
            continue;
        }
        r = fd_dup(e, &to->fds[fd]);
        if (r == 0) {
            to->fds[fd].cloexec = e->cloexec;
            /* Both processes close it themselves; the sweep at either's end must not. */
            if (e->kind == ESPIX_UM_FD_FILE) {
                espix_fs_fd_disown(e->kfd);
            }
        } else {
            to->fds[fd] = (espix_um_fd_t){ 0 };
        }
    }
    xSemaphoreGive(from->lock);
    if (r != 0) {
        espix_um_fds_drop(to);
    }
    return r;
}

/* A copy of e at the lowest free number from `from`. */
static int32_t fd_dup_from(espix_um_proc_t *p, const espix_um_fd_t *e, uint32_t from, bool cloexec)
{
    espix_um_fd_t d;
    const int32_t r = fd_dup(e, &d);
    if (r < 0) {
        return r;
    }
    d.cloexec = cloexec;
    const int n = um_fd_install(p, &d, from);
    if (n < 0) {
        um_fd_release(&d);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

_Static_assert(ESPIX_SYS_PATH_MAX == ESPIX_PATH_MAX, "the app-facing path limit is the kernel's");

static int32_t path_in(um_call_t *c, uint32_t uva, char *buf)
{
    const int r = espix_um_strin(c->p->as, buf, uva, ESPIX_PATH_MAX);
    return (r < 0) ? r : 0;
}

/* stdin with no terminal behind it (an exec without a pty): up to a newline, or what the end of input leaves. */
static int32_t read_std(um_call_t *c, FILE *in, uint32_t uva, uint32_t len)
{
    /* Copied out a chunk at a time: getc() may block, so no user page is held across it. */
    char buf[256];
    uint32_t done = 0;
    bool more = true;
    while (more && done < len) {
        uint32_t n = 0;
        while (n < sizeof(buf) && done + n < len) {
            const int ch = getc(in);
            if (ch == EOF) {
                /* A signal for this thread ended the wait, not the input. */
                if (um_sig_due(c)) {
                    clearerr(in);
                    if (done + n == 0) {
                        return -EINTR;
                    }
                }
                more = false;
                break;
            }
            buf[n++] = (char)ch;
            if (ch == '\n') {
                more = false;
                break;
            }
        }
        if (n > 0 && espix_um_copyout(c->p->as, uva + done, buf, n) < 0) {
            return done ? (int32_t)done : -EFAULT;
        }
        done += n;
    }
    return (int32_t)done;
}

/*
 * stdin that is a terminal: the tty's own read, which poll() waits on too, so a byte poll counts is
 * never held in a stream buffer it cannot see. VMIN, VTIME and canonical lines are the tty's.
 */
static int32_t read_tty(um_call_t *c, espix_tty_t *tty, uint32_t uva, uint32_t len)
{
    char buf[256];
    for (;;) {
        const ssize_t n = espix_tty_read(tty, buf, MIN(len, (uint32_t)sizeof(buf)), false);
        if (n == -EINTR && !um_nommu(c) && !um_sig_due(c)) {
            continue;       /* nothing for this thread: the wait goes on */
        }
        if (n <= 0) {
            return (int32_t)n;
        }
        return (espix_um_copyout(c->p->as, uva, buf, (size_t)n) < 0) ? -EFAULT : (int32_t)n;
    }
}

/*
 * A pipe through a buffer of the kernel's: a read returns what one wait brings, and a write of
 * PIPE_BUF or less goes in whole, neither holding a user page while it waits.
 */
#define PIPE_CHUNK 512

static int32_t pipe_io(um_call_t *c, int kfd, uint32_t uva, uint32_t len, bool out)
{
    char buf[PIPE_CHUNK];
    if (!out) {
        const ssize_t got = read(kfd, buf, MIN(len, sizeof(buf)));
        if (got <= 0) {
            return (got < 0) ? -errno : 0;
        }
        return (espix_um_copyout(c->p->as, uva, buf, (size_t)got) < 0) ? -EFAULT : (int32_t)got;
    }
    uint32_t done = 0;
    while (done < len) {
        const uint32_t n = MIN(len - done, (uint32_t)sizeof(buf));
        if (espix_um_copyin(c->p->as, buf, uva + done, n) < 0) {
            return done ? (int32_t)done : -EFAULT;
        }
        const ssize_t put = write(kfd, buf, n);
        if (put < 0) {
            if (errno == EPIPE) {
                um_raise(c, SIGPIPE);
            }
            return done ? (int32_t)done : -errno;
        }
        done += (uint32_t)put;
        if ((uint32_t)put < n) {
            break;
        }
    }
    return (int32_t)done;
}

/* The most of an app's buffer one file call carries: a filesystem sees the app's sizes, not pages. */
#define UM_FILE_CHUNK (64u * 1024u)

static ssize_t file_call(int kfd, void *k, uint32_t n, bool out, int64_t off)
{
    if (off < 0) {
        return out ? write(kfd, k, n) : read(kfd, k, n);
    }
    return out ? pwrite(kfd, k, n, (off_t)off) : pread(kfd, k, n, (off_t)off);
}

/* Copies between an app's buffer and k, a page at a time; the bytes copied. */
static uint32_t user_copy(espix_um_as_t *as, uint32_t uva, uint8_t *k, uint32_t len, bool to_user)
{
    uint32_t done = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        uint8_t *const u = espix_um_user_pin(as, va, to_user ? PTE_W : PTE_R);
        if (u == NULL) {
            break;
        }
        const uint32_t n = MIN(len - done, PG - (va & (PG - 1)));
        memcpy(to_user ? u : k + done, to_user ? k + done : u, n);
        espix_um_user_unpin(as);
        done += n;
    }
    return done;
}

/* A file's read or write of an app's buffer, at off or (off < 0) its own offset. */
static int32_t file_rw(um_call_t *c, int kfd, uint32_t uva, uint32_t len, bool out, int64_t off)
{
    espix_um_as_t *const as = c->p->as;
    const uint32_t first = PG - (uva & (PG - 1));
    uint8_t *const b = (len > first) ? espix_malloc(MIN(len, UM_FILE_CHUNK))
                                     : NULL;
    uint32_t done = 0;
    int32_t err = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        const int64_t at = (off < 0) ? off : off + done;
        uint32_t asked, want;
        ssize_t n;
        if (b == NULL) {
            /* A page at a time, straight from the app's frame. */
            void *const k = espix_um_user_pin(as, va, out ? PTE_R : PTE_W);
            if (k == NULL) {
                err = -EFAULT;
                break;
            }
            asked = want = MIN(len - done, PG - (va & (PG - 1)));
            n = file_call(kfd, k, want, out, at);
            espix_um_user_unpin(as);
        } else if (out) {
            asked = MIN(len - done, UM_FILE_CHUNK);
            want  = user_copy(as, va, b, asked, false);
            if (want == 0) {
                err = -EFAULT;
                break;
            }
            n = file_call(kfd, b, want, out, at);
        } else {
            asked = want = MIN(len - done, UM_FILE_CHUNK);
            /* The first page checked before the file gives anything up. */
            if (espix_um_user_pin(as, va, PTE_W) == NULL) {
                err = -EFAULT;
                break;
            }
            espix_um_user_unpin(as);
            n = file_call(kfd, b, want, out, at);
            if (n > 0) {
                const uint32_t put = user_copy(as, va, b, (uint32_t)n, true);
                if (put < (uint32_t)n) {
                    /* What the app cannot take stays in the file, as Linux leaves it. */
                    if (off < 0) {
                        (void)lseek(kfd, -(off_t)((uint32_t)n - put), SEEK_CUR);
                    }
                    done += put;
                    err = -EFAULT;
                    break;
                }
            }
        }
        if (n < 0) {
            err = -errno;
            break;
        }
        done += (uint32_t)n;
        if ((uint32_t)n < want || want < asked) {
            break;
        }
    }
    free(b);
    return done ? (int32_t)done : err;
}

static int32_t um_sys_read(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const uint32_t uva = c->a[1], len = c->a[2];
    if (e == NULL) {
        return -EBADF;
    }
    if (e->kind == ESPIX_UM_FD_STD) {
        if (e->std != 0 && e->std != ESPIX_UM_TTY) {
            return -EBADF;
        }
        espix_tty_t *const tty = um_fd_tty(c->t->slot, e);
        return (tty != NULL) ? read_tty(c, tty, uva, len) : read_std(c, um_std_stream(c, 0), uva, len);
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        return um_sock_read(c, c->a[0], uva, len);
    }
    if (e->kind != ESPIX_UM_FD_FILE) {
        return -EISDIR;
    }
    if (espix_pipe_is(e->kfd)) {
        return pipe_io(c, e->kfd, uva, len, false);
    }
    return file_rw(c, e->kfd, uva, len, false, -1);
}

/* At most n bytes of a stream into kernel memory, as one read() gives them: a terminal, a pipe, a socket or redirected input. */
static int32_t kread(um_call_t *c, uint32_t fd, char *buf, uint32_t n)
{
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    if (e == NULL || (e->kind == ESPIX_UM_FD_STD && e->std != 0 && e->std != ESPIX_UM_TTY)) {
        return -EBADF;
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        return um_sock_kread(c, fd, buf, n);
    }
    if (e->kind == ESPIX_UM_FD_FILE) {
        const ssize_t got = read(e->kfd, buf, n);
        return (got < 0) ? -errno : (int32_t)got;
    }
    espix_tty_t *const tty = (e->kind == ESPIX_UM_FD_STD) ? um_fd_tty(c->t->slot, e) : NULL;
    if (tty == NULL) {
        return (e->kind == ESPIX_UM_FD_STD) ? -EAGAIN : -EISDIR;
    }
    ssize_t got;
    do {
        got = espix_tty_read(tty, buf, n, false);
    } while (got == -EINTR && !um_nommu(c) && !um_sig_due(c));
    return (int32_t)got;
}

/* The most a readv or a socket's writev moves through the kernel at once: a FILE's buffer and the caller's. */
#define UM_IOV_CHUNK 4096u

static int32_t iov_in(um_call_t *c, uint32_t uiov, uint32_t i, struct espix_iovec *v)
{
    return espix_um_copyin(c->p->as, v, uiov + i * sizeof(*v), sizeof(*v));
}

/* A file's segments in turn; a stream's through one read, which waits once however many there are. */
static int32_t um_sys_readv(um_call_t *c)
{
    const uint32_t fd = c->a[0], uiov = c->a[1], n = c->a[2];
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    if (e == NULL || n > UM_IOV_MAX) {
        return (e == NULL) ? -EBADF : -EINVAL;
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        const int32_t r = um_sock_vec(c, fd, uiov, n, false);
        if (r != -ENOTSOCK) {
            return r;
        }
    }
    struct espix_iovec v;
    const bool in_turn = (e->kind == ESPIX_UM_FD_FILE && !espix_pipe_is(e->kfd)) ||
                         (e->kind == ESPIX_UM_FD_STD && um_fd_tty(c->t->slot, e) == NULL);
    if (in_turn) {
        int32_t done = 0;
        for (uint32_t i = 0; i < n; i++) {
            int32_t r = iov_in(c, uiov, i, &v);
            if (r == 0 && v.len > 0) {
                const uint32_t a[3] = { fd, v.base, v.len };
                um_call_t one = *c;
                one.a = a;
                r = um_sys_read(&one);
            }
            if (r < 0) {
                return (done > 0) ? done : r;
            }
            done += r;
            if ((uint32_t)r < v.len) {
                break;
            }
        }
        return done;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < n && total < UM_IOV_CHUNK; i++) {
        const int32_t r = iov_in(c, uiov, i, &v);
        if (r < 0) {
            return r;
        }
        total += MIN(v.len, UM_IOV_CHUNK - total);
    }
    if (total == 0) {
        return 0;
    }
    char *const buf = espix_malloc(total);
    if (buf == NULL) {
        return -ENOMEM;
    }
    const int32_t got = kread(c, fd, buf, total);
    int32_t r = 0;
    for (uint32_t i = 0, at = 0; r == 0 && got > 0 && i < n && at < (uint32_t)got; i++) {
        r = iov_in(c, uiov, i, &v);
        const uint32_t part = MIN(v.len, (uint32_t)got - at);
        r = (r == 0) ? espix_um_copyout(c->p->as, v.base, buf + at, part) : r;
        at += part;
    }
    free(buf);
    return (r < 0) ? r : got;
}

/* The whole of a short vector as one piece, so a pipe's or a socket's reader sees it as one write. */
static int32_t um_sys_writev(um_call_t *c)
{
    const uint32_t fd = c->a[0], uiov = c->a[1], n = c->a[2];
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    if (e == NULL || n > UM_IOV_MAX) {
        return (e == NULL) ? -EBADF : -EINVAL;
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        const int32_t r = um_sock_vec(c, fd, uiov, n, true);
        if (r != -ENOTSOCK) {
            return r;
        }
    }
    struct espix_iovec v;
    if (e->kind == ESPIX_UM_FD_SOCK || (e->kind == ESPIX_UM_FD_FILE && espix_pipe_is(e->kfd))) {
        char buf[PIPE_CHUNK];
        uint32_t total = 0, i;
        for (i = 0; i < n; i++) {
            const int32_t r = iov_in(c, uiov, i, &v);
            if (r < 0) {
                return r;
            }
            if (v.len > sizeof(buf) - total) {
                break;
            }
            const int32_t w = espix_um_copyin(c->p->as, buf + total, v.base, v.len);
            if (w < 0) {
                return w;
            }
            total += v.len;
        }
        if (i == n) {
            if (e->kind == ESPIX_UM_FD_SOCK) {
                return um_sock_kwrite(c, fd, buf, total);
            }
            const ssize_t put = write(e->kfd, buf, total);
            if (put < 0 && errno == EPIPE) {
                um_raise(c, SIGPIPE);
                return -EPIPE;
            }
            return (put < 0) ? -errno : (int32_t)put;
        }
    }
    int32_t done = 0;
    for (uint32_t i = 0; i < n; i++) {
        int32_t r = iov_in(c, uiov, i, &v);
        if (r == 0 && v.len > 0) {
            const uint32_t a[3] = { fd, v.base, v.len };
            um_call_t one = *c;
            one.a = a;
            r = um_sys_write(&one);
        }
        if (r < 0) {
            return (done > 0) ? done : r;
        }
        done += r;
        if ((uint32_t)r < v.len) {
            break;
        }
    }
    return done;
}

static int32_t um_sys_write(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const uint32_t uva = c->a[1], len = c->a[2];
    if (e == NULL || (e->kind == ESPIX_UM_FD_STD && e->std == 0)) {
        return -EBADF;
    }
    if (e->kind == ESPIX_UM_FD_DIR) {
        return -EISDIR;
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        return um_sock_write(c, c->a[0], uva, len);
    }
    if (e->kind == ESPIX_UM_FD_FILE && espix_pipe_is(e->kfd)) {
        return pipe_io(c, e->kfd, uva, len, true);
    }
    if (e->kind != ESPIX_UM_FD_STD) {
        return file_rw(c, e->kfd, uva, len, true, -1);
    }
    espix_tty_t *const tty = (e->std == ESPIX_UM_TTY) ? um_fd_tty(c->t->slot, e) : NULL;
    if (e->std == ESPIX_UM_TTY && tty == NULL) {
        return -EIO;
    }
    FILE *const out = (tty == NULL) ? um_std_stream(c, e->std) : NULL;
    uint32_t done = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        const void *k = espix_um_user_pin(c->p->as, va, PTE_R);
        if (k == NULL) {
            if (done == 0) {
                return -EFAULT;
            }
            break;
        }
        const uint32_t want = MIN(len - done, PG - (va & (PG - 1)));
        const ssize_t put = (tty != NULL) ? espix_tty_write(tty, k, want) : (ssize_t)fwrite(k, 1, want, out);
        espix_um_user_unpin(c->p->as);
        if (put < 0) {
            if (done == 0) {
                return (tty != NULL) ? (int32_t)put : -errno;
            }
            break;
        }
        done += (uint32_t)put;
        if ((uint32_t)put < want) {
            break;
        }
    }
    if (out != NULL) {
        fflush(out);
    }
    return (int32_t)done;
}

/* pread and pwrite: a file's bytes at an offset, its own offset untouched. */
static int32_t file_at(um_call_t *c, bool out)
{
    const espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const uint32_t uva = c->a[1], len = c->a[2];
    const int64_t off = (int64_t)((uint64_t)c->a[4] << 32 | c->a[3]);
    if (e == NULL) {
        return -EBADF;
    }
    if (e->kind != ESPIX_UM_FD_FILE) {
        return (e->kind == ESPIX_UM_FD_DIR) ? -EISDIR : -ESPIPE;
    }
    if (off < 0) {
        return -EINVAL;
    }
    return file_rw(c, e->kfd, uva, len, out, off);
}

static int32_t um_sys_pread(um_call_t *c)  { return file_at(c, false); }
static int32_t um_sys_pwrite(um_call_t *c) { return file_at(c, true); }

/* The absolute path that path names: from the cwd (AT_FDCWD), or a directory descriptor's. */
static int32_t at_resolve(um_call_t *c, int dirfd, const char *path, char *abs)
{
    if (path[0] == '\0') {
        return -ENOENT;
    }
    const char *from = espix_proc_cwd();
    char base[ESPIX_PATH_MAX];
    if (path[0] != '/' && dirfd != LX_AT_FDCWD) {
        xSemaphoreTake(c->p->lock, portMAX_DELAY);
        const espix_um_fd_t *const e = um_fd_get(c->p, (uint32_t)dirfd);
        const int32_t r = (e == NULL) ? -EBADF
                        : (e->kind != ESPIX_UM_FD_DIR || e->dir_path == NULL) ? -ENOTDIR : 0;
        if (r == 0) {
            strlcpy(base, e->dir_path, sizeof(base));
        }
        xSemaphoreGive(c->p->lock);
        if (r < 0) {
            return r;
        }
        from = base;
    }
    if (espix_fs_resolve(from, path, abs, ESPIX_PATH_MAX) != ESP_OK) {
        return -ENAMETOOLONG;
    }
    /* A slash after a name says it is a directory. */
    struct stat st;
    return (path[strlen(path) - 1] == '/' && stat(abs, &st) == 0 && !S_ISDIR(st.st_mode)) ? -ENOTDIR : 0;
}

static int32_t at_path(um_call_t *c, int dirfd, uint32_t uva, char *abs)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = path_in(c, uva, path);
    return (r < 0) ? r : at_resolve(c, dirfd, path, abs);
}

/* The descriptor /dev/stdin, /dev/stdout, /dev/stderr, /dev/fd/N or /proc/self/fd/N names, or -1 for any other path. */
static int self_fd_of(const char *path)
{
    static const char *const std[] = { "/dev/stdin", "/dev/stdout", "/dev/stderr" };
    for (int i = 0; i < 3; i++) {
        if (strcmp(path, std[i]) == 0) {
            return i;
        }
    }
    const char *n = (strncmp(path, "/dev/fd/", 8) == 0)        ? path + 8
                  : (strncmp(path, "/proc/self/fd/", 14) == 0) ? path + 14
                                                               : NULL;
    if (n == NULL || *n < '0' || *n > '9') {
        return -1;
    }
    char *end = NULL;
    const long v = strtol(n, &end, 10);
    return (*end == '\0' && v < ESPIX_UM_FDS) ? (int)v : -1;
}

static int32_t open_dir(um_call_t *c, char path[ESPIX_PATH_MAX], uint32_t flags)
{
    struct stat st;
    if ((flags & LX_O_NOFOLLOW) && espix_fs_lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
        return -ENOTDIR;
    }
    /* What names under it are resolved from, so without links. */
    if (espix_fs_real(path, path, ESPIX_PATH_MAX) != 0) {
        return -errno;
    }
    espix_um_fd_t e = { .kind = ESPIX_UM_FD_DIR, .cloexec = (flags & LX_O_CLOEXEC) != 0, .dir = opendir(path) };
    if (e.dir == NULL) {
        const int err = errno;
        return (stat(path, &st) == 0 && !S_ISDIR(st.st_mode)) ? -ENOTDIR : -err;
    }
    e.dir_path = strdup(path);
    const int fd = um_fd_install(c->p, &e, 0);
    if (fd < 0) {
        um_fd_release(&e);
    }
    return fd;
}

static int32_t um_sys_openat(um_call_t *c)
{
    const uint32_t flags = c->a[2];
    const bool cloexec = (flags & LX_O_CLOEXEC) != 0;
    char path[ESPIX_PATH_MAX];
    int32_t r = at_path(c, (int)c->a[0], c->a[1], path);
    if (r < 0) {
        return r;
    }
    /* Linux's links to the caller's own descriptors: a duplicate of the one named. */
    const int self = self_fd_of(path);
    if (self >= 0) {
        const espix_um_fd_t *const s = um_fd_get(c->p, (uint32_t)self);
        return (s == NULL) ? -ENOENT : fd_dup_from(c->p, s, 0, cloexec);
    }
    if (flags & LX_O_DIRECTORY) {
        return open_dir(c, path, flags);
    }
    if (strcmp(path, "/dev/tty") == 0) {
        const espix_proc_slot_t *const slot = c->t->slot;
        if (slot->std_tty == NULL || slot->detached || espix_tty_is_pipe(slot->std_tty)) {
            return -ENXIO;      /* no controlling terminal */
        }
        espix_um_fd_t e = { .kind = ESPIX_UM_FD_STD, .std = ESPIX_UM_TTY, .cloexec = cloexec };
        const int fd = um_fd_install(c->p, &e, 0);
        if (fd < 0) {
            um_fd_release(&e);
        }
        return fd;
    }
    if (strcmp(path, "/dev/net/tun") == 0) {
        return um_tun_open(c, flags);
    }
    int kfd = open(path, lx_open_in(flags), (mode_t)c->a[3]);
    const bool fifo = kfd < 0 && errno == ENXIO && (kfd = espix_fifo_open(path, lx_open_in(flags))) >= 0;
    r = (kfd < 0) ? -errno : um_fd_add(c->p, kfd, cloexec);
    struct stat st;
    if (kfd < 0 && (flags & (LX_O_ACCMODE | LX_O_CREAT | LX_O_TRUNC)) == 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return open_dir(c, path, flags);
    }
    /* The process's own by now, to go with it should it end in there. */
    if (fifo && r >= 0 && espix_fifo_wait(kfd) != 0) {
        const int why = errno;
        (void)um_fd_close(c->p, (uint32_t)r);
        r = -why;
    }
    return r;
}

static int32_t um_sys_readlinkat(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    int32_t r = at_path(c, (int)c->a[0], c->a[1], path);
    if (r < 0) {
        return r;
    }
    char target[ESPIX_PATH_MAX];
    const ssize_t len = espix_fs_readlink(path, target, sizeof(target));
    if (len <= 0) {
        return (len < 0) ? -errno : -ENOENT;
    }
    const size_t n = MIN((size_t)len, (size_t)c->a[3]);
    return (espix_um_copyout(c->p->as, c->a[2], target, n) < 0) ? -EFAULT : (int32_t)n;
}

/* uname(): uname(1)'s fields, from the same places; the release is the version, the version the build. */
static int32_t um_sys_uname(um_call_t *c)
{
    struct espix_utsname u = { 0 };
    strlcpy(u.sysname, "espix", sizeof(u.sysname));
    strlcpy(u.nodename, espix_nodename(), sizeof(u.nodename));
    strlcpy(u.release, espix_version(), sizeof(u.release));
    snprintf(u.version, sizeof(u.version), "#%s", espix_build_is_release() ? "1" : espix_build_id());
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    strlcpy(u.machine, "xtensa", sizeof(u.machine));
#else
    strlcpy(u.machine, "riscv32", sizeof(u.machine));
#endif
    strlcpy(u.domainname, "(none)", sizeof(u.domainname));
    return espix_um_copyout(c->p->as, c->a[0], &u, sizeof(u));
}

static int32_t um_sys_close(um_call_t *c)
{
    return um_fd_close(c->p, c->a[0]);
}

static int32_t um_sys_llseek(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const int64_t off = (int64_t)(((uint64_t)c->a[1] << 32) | c->a[2]);
    const int whence = (int)c->a[4];
    if (e == NULL) {
        return -EBADF;
    }
    uint64_t pos;
    if (e->kind == ESPIX_UM_FD_FILE) {
        const off_t r = lseek(e->kfd, (off_t)off, whence);
        if (r < 0) {
            return -errno;
        }
        pos = (uint64_t)r;
    } else if (e->kind == ESPIX_UM_FD_DIR && off == 0 && whence == SEEK_SET) {
        rewinddir(e->dir);
        pos = 0;
    } else {
        return (e->kind == ESPIX_UM_FD_DIR) ? -EINVAL : -ESPIPE;
    }
    return espix_um_copyout(c->p->as, c->a[3], &pos, sizeof(pos));
}

static int32_t fd_path(um_call_t *c, uint32_t fd, char path[ESPIX_PATH_MAX]);

static int32_t fd_stat(um_call_t *c, uint32_t fd, struct stat *st)
{
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    if (e == NULL) {
        return -EBADF;
    }
    if (e->kind == ESPIX_UM_FD_FILE) {
        return um_kret(fstat(e->kfd, st));
    }
    char path[ESPIX_PATH_MAX];
    if (e->kind == ESPIX_UM_FD_DIR && fd_path(c, fd, path) == 0 && stat(path, st) == 0) {
        return 0;
    }
    st->st_mode = (e->kind == ESPIX_UM_FD_DIR)  ? (S_IFDIR | 0755) /* deleted since */
                : (e->kind != ESPIX_UM_FD_SOCK) ? (S_IFCHR | 0620) : e->sock->is_tun ? (S_IFCHR | 0666) : (S_IFSOCK | 0777);
    st->st_nlink = 1;
    if (e->kind == ESPIX_UM_FD_SOCK) {
        espix_fs_set_ino(st, e->sock->no);
    }
    return 0;
}

#define LX_STATX_BASIC 0x7ffu

/* Linux's split of a device number, which user/include/sys/sysmacros.h puts back. */
static uint32_t dev_major(uint32_t dev) { return (dev >> 8) & 0xfffu; }
static uint32_t dev_minor(uint32_t dev) { return (dev & 0xffu) | ((dev >> 12) & 0xfff00u); }

/* Every stat: a path's, or with AT_EMPTY_PATH and an empty path a descriptor's. */
static int32_t um_sys_statx(um_call_t *c)
{
    const int dirfd = (int)c->a[0];
    char path[ESPIX_PATH_MAX], abs[ESPIX_PATH_MAX];
    struct stat st = { 0 };
    int32_t r = path_in(c, c->a[1], path);
    if (r == 0 && path[0] == '\0' && (c->a[2] & LX_AT_EMPTY_PATH)) {
        r = (dirfd == LX_AT_FDCWD) ? um_kret(stat(espix_proc_cwd(), &st)) : fd_stat(c, (uint32_t)dirfd, &st);
    } else if (r == 0) {
        r = at_resolve(c, dirfd, path, abs);
        r = (r != 0) ? r : um_kret((c->a[2] & LX_AT_NOFOLLOW) ? espix_fs_lstat(abs, &st) : stat(abs, &st));
    }
    if (r != 0) {
        return r;
    }
    const struct espix_statx x = {
        .mask = LX_STATX_BASIC, .blksize = (uint32_t)st.st_blksize, .nlink = st.st_nlink, .uid = st.st_uid,
        .gid = st.st_gid, .mode = (uint16_t)st.st_mode, .ino = espix_fs_ino(&st), .size = (uint64_t)st.st_size,
        .blocks = (uint64_t)st.st_blocks, .atime.sec = st.st_atime, .ctime.sec = st.st_ctime,
        .mtime.sec = st.st_mtime, .rdev_major = dev_major((uint32_t)st.st_rdev),
        .rdev_minor = dev_minor((uint32_t)st.st_rdev), .dev_major = dev_major((uint32_t)st.st_dev),
        .dev_minor = dev_minor((uint32_t)st.st_dev),
    };
    return espix_um_copyout(c->p->as, c->a[4], &x, sizeof(x));
}

/* A call that takes one path and an int; the path from the cwd, or from a directory descriptor in a0. */
#define PATH_CALL(name, expr)                       \
    static int32_t um_sys_##name(um_call_t *c)         \
    {                                               \
        char path[ESPIX_PATH_MAX];                  \
        const int32_t r = path_in(c, c->a[0], path); \
        return (r < 0) ? r : um_kret(expr);            \
    }
#define AT_CALL(name, expr)                         \
    static int32_t um_sys_##name(um_call_t *c)         \
    {                                               \
        char path[ESPIX_PATH_MAX];                  \
        const int32_t r = at_path(c, (int)c->a[0], c->a[1], path); \
        return (r < 0) ? r : um_kret(expr);            \
    }

AT_CALL(unlinkat, (c->a[2] & LX_AT_REMOVEDIR) ? rmdir(path) : unlink(path))
AT_CALL(mkdirat,  mkdir(path, (mode_t)c->a[2]))
AT_CALL(fchmodat, espix_abi_chmod(path, (mode_t)c->a[2]))
AT_CALL(fchownat, espix_abi_chown(path, c->a[2], c->a[3], !(c->a[4] & LX_AT_NOFOLLOW)))
PATH_CALL(chdir,  espix_abi_chdir(path))
PATH_CALL(truncate, truncate(path, (off_t)(((uint64_t)c->a[2] << 32) | c->a[1])))

/* The name of what descriptor fd is open on; EINVAL for what has none, a pipe or a socket. */
static int32_t fd_path(um_call_t *c, uint32_t fd, char path[ESPIX_PATH_MAX])
{
    int kfd = -1;
    xSemaphoreTake(c->p->lock, portMAX_DELAY);
    const espix_um_fd_t *const e = um_fd_get(c->p, fd);
    int32_t r = (e == NULL) ? -EBADF : -EINVAL;
    if (e != NULL && e->kind == ESPIX_UM_FD_DIR && e->dir_path != NULL) {
        strlcpy(path, e->dir_path, ESPIX_PATH_MAX);
        r = 0;
    } else if (e != NULL && e->kind == ESPIX_UM_FD_FILE) {
        kfd = e->kfd;
    }
    xSemaphoreGive(c->p->lock);
    if (kfd >= 0) {
        r = espix_fs_fd_path(kfd, path, ESPIX_PATH_MAX) ? 0 : -EINVAL;
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* /proc/<pid>/fd                                                      */
/* ------------------------------------------------------------------ */

uint32_t um_sock_no(void)
{
    static uint32_t s_no;
    return __atomic_add_fetch(&s_no, 1, __ATOMIC_RELAXED);
}

/* A process's table by its pid, with the process table's lock and its own held; NULL, and neither, without one. */
static espix_um_proc_t *table_hold(espix_pid_t pid, espix_proc_slot_t **slot)
{
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    *slot = espix_proc_find(pid);
    espix_um_thread_t *const t = (*slot != NULL && !(*slot)->released) ? espix_posix_thread_of(*slot) : NULL;
    /* Not for ever: a holder of the inner one may want the outer. */
    if (t != NULL && xSemaphoreTake(t->proc->lock, pdMS_TO_TICKS(100))) {
        return t->proc;
    }
    xSemaphoreGive(g_espix_proc_lock);
    return NULL;
}

static void table_leave(espix_um_proc_t *p)
{
    xSemaphoreGive(p->lock);
    xSemaphoreGive(g_espix_proc_lock);
}

int espix_proc_fd_next(espix_pid_t pid, int from)
{
    espix_proc_slot_t *slot;
    espix_um_proc_t *const p = table_hold(pid, &slot);
    int fd = from;
    while (p != NULL && fd < ESPIX_UM_FDS && um_fd_get(p, (uint32_t)fd) == NULL) {
        fd++;
    }
    if (p != NULL) {
        table_leave(p);
    }
    return (p != NULL && fd < ESPIX_UM_FDS) ? fd : -1;
}

size_t espix_proc_fd(espix_pid_t pid, int fd, char *buf, size_t cap)
{
    espix_proc_slot_t *slot;
    espix_um_proc_t *const p = table_hold(pid, &slot);
    if (p == NULL) {
        return 0;
    }
    int kfd = -1;
    buf[0] = '\0';
    const espix_um_fd_t *const e = um_fd_get(p, (uint32_t)fd);
    if (e != NULL && e->kind == ESPIX_UM_FD_FILE) {
        kfd = e->kfd;
    } else if (e != NULL && e->kind == ESPIX_UM_FD_DIR) {
        strlcpy(buf, e->dir_path, cap);
    } else if (e != NULL && e->kind == ESPIX_UM_FD_SOCK && e->sock->is_tun) {
        strlcpy(buf, "/dev/net/tun", cap);
    } else if (e != NULL && e->kind == ESPIX_UM_FD_SOCK) {
        snprintf(buf, cap, "socket:[%u]", (unsigned)e->sock->no);
    } else if (e != NULL) {
        const espix_tty_t *const tty = um_fd_tty(slot, e);
        strlcpy(buf, (tty != NULL && !espix_tty_is_pipe(tty)) ? "/dev/tty" : "pipe:[0]", cap);
    }
    table_leave(p);
    /* Without the locks, which the filesystem's come before. Closed meanwhile, it has no name. */
    if (kfd >= 0 && espix_pipe_is(kfd)) {
        espix_pipe_name(kfd, buf, cap);
    } else if (kfd >= 0 && !espix_fs_fd_name(kfd, buf, cap)) {
        buf[0] = '\0';
    }
    return strlen(buf);
}

static int32_t um_sys_fchdir(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = fd_path(c, c->a[0], path);
    return (r == -EINVAL) ? -ENOTDIR : (r < 0) ? r : um_kret(espix_abi_chdir(path));
}

static int32_t um_sys_fchmod(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = fd_path(c, c->a[0], path);
    return (r < 0) ? r : um_kret(espix_abi_chmod(path, (mode_t)c->a[1]));
}

static int32_t um_sys_fchown(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = fd_path(c, c->a[0], path);
    return (r < 0) ? r : um_kret(espix_abi_chown(path, c->a[1], c->a[2], true));
}

static int32_t um_sys_symlinkat(um_call_t *c)
{
    char target[ESPIX_PATH_MAX], path[ESPIX_PATH_MAX];
    int32_t r = path_in(c, c->a[0], target);
    r = (r == 0) ? at_path(c, (int)c->a[1], c->a[2], path) : r;
    return (r < 0) ? r : um_kret(espix_fs_symlink(target, path));
}

static int32_t um_sys_mknodat(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const mode_t mode = (mode_t)(c->a[2] & (S_IFMT | (07777 & ~espix_proc_umask())));
    int32_t r = at_path(c, (int)c->a[0], c->a[1], path);
    if (r < 0) {
        return r;
    }
    switch (mode & S_IFMT) {
    case 0:
    case S_IFREG: {
        const int kfd = open(path, O_WRONLY | O_CREAT | O_EXCL, (mode_t)c->a[2] & 07777);
        return (kfd < 0) ? -errno : um_kret(close(kfd));
    }
    case S_IFIFO:
        return um_kret(espix_mkfifo(path, mode));
    case S_IFSOCK: {
        uint64_t id;
        return um_kret(espix_fs_mknod(path, mode, &id));
    }
    default:
        return ((mode & S_IFMT) == S_IFCHR || (mode & S_IFMT) == S_IFBLK || (mode & S_IFMT) == S_IFDIR) ? -EPERM : -EINVAL;
    }
}

static int32_t um_sys_linkat(um_call_t *c)
{
    char from[ESPIX_PATH_MAX], to[ESPIX_PATH_MAX];
    int32_t r = (c->a[4] & ~LX_AT_FOLLOW) ? -EINVAL : at_path(c, (int)c->a[0], c->a[1], from);
    if (r == 0 && (c->a[4] & LX_AT_FOLLOW)) {
        r = um_kret(espix_fs_real(from, from, sizeof(from)));
    }
    r = (r == 0) ? at_path(c, (int)c->a[2], c->a[3], to) : r;
    return (r < 0) ? r : um_kret(link(from, to));
}

static int32_t um_sys_faccessat(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = (c->a[2] & ~7u) ? -EINVAL : at_path(c, (int)c->a[0], c->a[1], path);
    return (r != 0) ? r : um_kret(access(path, (int)c->a[2]));
}

#define FS_BLOCK 4096u

/* The filesystem holding an absolute path: the mount with the longest name over it, or the root. */
static int32_t statfs_out(um_call_t *c, const char *abs, uint32_t size, uint32_t uout)
{
    struct espix_statfs s = { .bsize = FS_BLOCK, .frsize = FS_BLOCK, .namelen = 255 };
    if (size != sizeof(s)) {
        return -EINVAL;
    }
    if (strncmp(abs, "/proc", 5) == 0 && (abs[5] == '/' || abs[5] == '\0')) {
        s.type = 0x9fa0;        /* PROC_SUPER_MAGIC */
        return espix_um_copyout(c->p->as, uout, &s, sizeof(s));
    }
    char mount[ESPIX_PATH_MAX] = "";
    if (strncmp(abs, "/run", 4) == 0 && (abs[4] == '/' || abs[4] == '\0')) {
        strcpy(mount, "/run");
    }
    s.flags = (mount[0] == '\0' && espix_fs_root_state() == ESPIX_FS_ROOT_RO) ? ESPIX_FS_RDONLY : 0;
    espix_fs_mount_t m;
    for (size_t i = 0; espix_fs_mount_info(i, &m) == ESP_OK; i++) {
        const size_t n = strlen(m.path);
        if (strncmp(abs, m.path, n) == 0 && (abs[n] == '/' || abs[n] == '\0') && n > strlen(mount)) {
            strlcpy(mount, m.path, sizeof(mount));
            s.flags = m.flags;
        }
    }
    uint64_t total = 0, avail = 0;
    if (mount[0] == '\0') {
        espix_fs_info_t root;
        if (espix_fs_stat_root(&root) != ESP_OK) {
            return -EIO;
        }
        total  = root.total_bytes;
        avail  = root.total_bytes - root.used_bytes;
    } else if (strcmp(mount, "/run") == 0) {
        s.type = 0x01021994;    /* TMPFS_MAGIC */
        espix_fs_stat_mem(&total, &avail);
    } else if (espix_fs_stat_fat(mount, &total, &avail) == ESP_OK) {
        s.type = 0x4d44;        /* MSDOS_SUPER_MAGIC */
    } else if (espix_fs_stat_ext(mount, &total, &avail) == ESP_OK) {
        s.type = 0xef53;        /* EXT4_SUPER_MAGIC */
    } else {
        return -EIO;
    }
    s.blocks = total / FS_BLOCK;
    s.bfree  = s.bavail = avail / FS_BLOCK;
    return espix_um_copyout(c->p->as, uout, &s, sizeof(s));
}

static int32_t um_sys_statfs(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    struct stat st;
    int32_t r = at_path(c, LX_AT_FDCWD, c->a[0], path);
    r = (r == 0) ? um_kret(stat(path, &st)) : r;
    r = (r == 0) ? um_kret(espix_fs_real(path, path, sizeof(path))) : r;
    return (r != 0) ? r : statfs_out(c, path, c->a[1], c->a[2]);
}

static int32_t um_sys_fstatfs(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    const int32_t r = fd_path(c, c->a[0], path);
    return (r != 0) ? r : statfs_out(c, path, c->a[1], c->a[2]);
}

#define LX_MS_REMOUNT 32u
/* MS_NODEV, _SYNCHRONOUS, _DIRSYNC, _SILENT and the kinds of atime: so already, or a hint. Not MS_BIND, _MOVE or _SHARED. */
#define LX_MS_NOTHING (4u | 16u | 128u | 1024u | 2048u | 32768u | (1u << 21) | (1u << 24) | (1u << 25))

static int32_t um_sys_mount(um_call_t *c)
{
    char dir[ESPIX_PATH_MAX], dev[ESPIX_PATH_MAX] = "", type[ESPIX_PATH_MAX], opts[ESPIX_PATH_MAX];
    const uint32_t flags = ((c->a[3] >> 16) == 0xc0ed) ? (c->a[3] & 0xffff) : c->a[3];      /* MS_MGC_VAL, of old programs */
    const espix_proc_info_t *const me = &c->t->slot->info;
    const uint16_t mask = (uint16_t)espix_proc_umask();
    espix_mount_opts_t o = {
        .type = type, .flags = flags & (ESPIX_FS_RDONLY | ESPIX_FS_NOSUID | ESPIX_FS_NOEXEC),
        .said = UINT32_MAX, .remount = (flags & LX_MS_REMOUNT) != 0, .user = me->uid,
        .uid = me->uid, .gid = me->gid, .fmask = mask, .dmask = mask,
    };
    if (flags & ~(o.flags | LX_MS_REMOUNT | LX_MS_NOTHING)) {
        return -EINVAL;
    }
    int32_t r = at_path(c, LX_AT_FDCWD, c->a[1], dir);
    if (r == 0 && !o.remount) {
        r = (c->a[2] == 0) ? -EINVAL : path_in(c, c->a[2], type);
        r = (r == 0 && c->a[0] != 0) ? at_path(c, LX_AT_FDCWD, c->a[0], dev) : r;
    }
    if (r == 0 && c->a[4] != 0) {
        r = path_in(c, c->a[4], opts);
        r = (r == 0 && espix_mount_options(&o, opts) != NULL) ? -EINVAL : r;
    }
    return (r != 0) ? r : espix_mount(dev, dir, &o, me->uid);
}

static int32_t um_sys_umount2(um_call_t *c)
{
    char dir[ESPIX_PATH_MAX];
    const int32_t r = (c->a[1] & ~(1u | 2u | 8u)) ? -EINVAL : at_path(c, LX_AT_FDCWD, c->a[0], dir);
    return (r != 0) ? r : espix_umount(dir, c->t->slot->info.uid);
}

static int32_t um_sys_sync(um_call_t *c)
{
    (void)c;
    espix_fs_sync_all();
    return 0;
}

/* renameat2(): none of its flags. */
static int32_t um_sys_renameat2(um_call_t *c)
{
    char from[ESPIX_PATH_MAX], to[ESPIX_PATH_MAX];
    int32_t r = (c->a[4] & ~LX_RENAME_NOREPLACE) ? -EINVAL : at_path(c, (int)c->a[0], c->a[1], from);
    if (r == 0) {
        r = at_path(c, (int)c->a[2], c->a[3], to);
    }
    return (r < 0) ? r : um_kret((c->a[4] != 0) ? espix_fs_rename_new(from, to) : rename(from, to));
}

static int32_t um_sys_ftruncate(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    if (e == NULL || e->kind != ESPIX_UM_FD_FILE) {
        return e ? -EINVAL : -EBADF;
    }
    return um_kret(ftruncate(e->kfd, (off_t)(((uint64_t)c->a[2] << 32) | c->a[1])));
}

static int32_t um_sys_fsync(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    if (e == NULL) {
        return -EBADF;
    }
    if (e->kind == ESPIX_UM_FD_SOCK) {
        return -EINVAL;
    }
    return (e->kind == ESPIX_UM_FD_FILE) ? um_kret(fsync(e->kfd)) : 0;
}

/* The filesystems keep whole seconds. */
static int32_t um_sys_utimensat(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    int32_t r = (c->a[1] == 0) ? fd_path(c, c->a[0], path) : at_path(c, (int)c->a[0], c->a[1], path);
    if (r < 0) {
        return r;
    }
    int (*const set)(const char *, const struct utimbuf *) = (c->a[3] & LX_AT_NOFOLLOW) ? espix_fs_lutime : utime;
    if (c->a[2] == 0) {
        return um_kret(set(path, NULL));
    }
    struct espix_timespec ts[2];
    r = espix_um_copyin(c->p->as, ts, c->a[2], sizeof(ts));
    struct stat st = { 0 };
    if (r == 0 && (ts[0].nsec == ESPIX_UTIME_OMIT || ts[1].nsec == ESPIX_UTIME_OMIT) &&
        ((c->a[3] & LX_AT_NOFOLLOW) ? espix_fs_lstat(path, &st) : stat(path, &st)) != 0) {
        r = -errno;
    }
    if (r < 0) {
        return r;
    }
    const time_t now  = time(NULL);
    const time_t was[2] = { st.st_atime, st.st_mtime };
    time_t to[2];
    for (int i = 0; i < 2; i++) {
        to[i] = (ts[i].nsec == ESPIX_UTIME_NOW) ? now : (ts[i].nsec == ESPIX_UTIME_OMIT) ? was[i] : (time_t)ts[i].sec;
    }
    const struct utimbuf k = { .actime = to[0], .modtime = to[1] };
    return um_kret(set(path, &k));
}

static int32_t um_sys_getcwd(um_call_t *c)
{
    char buf[ESPIX_PATH_MAX];
    struct stat st;
    if (espix_abi_getcwd(buf, sizeof(buf)) == NULL) {
        return -errno;
    }
    if (stat(buf, &st) != 0 && errno == ENOENT) {
        return -ENOENT;         /* deleted since */
    }
    const size_t n = strlen(buf) + 1;
    if (n > c->a[1]) {
        return -ERANGE;
    }
    const int r = espix_um_copyout(c->p->as, c->a[0], buf, n);
    return (r < 0) ? r : (int32_t)n;
}

static int32_t um_sys_dup(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    if (e == NULL) {
        return -EBADF;
    }
    return fd_dup_from(c->p, e, 0, false);
}

static int32_t um_sys_dup3(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const uint32_t n = c->a[1];
    if (n == c->a[0] || (c->a[2] & ~LX_O_CLOEXEC)) {
        return -EINVAL;
    }
    if (e == NULL || n >= ESPIX_UM_FDS) {
        return -EBADF;
    }
    espix_um_fd_t d;
    const int32_t r = fd_dup(e, &d);
    if (r < 0) {
        return r;
    }
    d.cloexec = c->a[2] != 0;
    xSemaphoreTake(c->p->lock, portMAX_DELAY);
    espix_um_fd_t old = c->p->fds[n];
    c->p->fds[n] = d;
    xSemaphoreGive(c->p->lock);
    fd_shut(c->p, &old);
    return (int32_t)n;
}

/* On fd's file, which another thread may close meanwhile: the lock is then not kept. */
static int32_t lock_set(um_call_t *c, const espix_um_fd_t *e, const espix_fs_lock_t *l, bool wait)
{
    espix_um_fd_t held;
    (void)fd_dup(e, &held);
    const int32_t r = espix_fs_lock(held.kfd, l, wait);
    const espix_um_fd_t *const now = um_fd_get(c->p, c->a[0]);
    if (r == 0 && l->process != NULL && (now == NULL || now->kind != ESPIX_UM_FD_FILE || now->kfd != held.kfd)) {
        espix_fs_lock_gone(held.kfd, l->process);
    }
    um_fd_release(&held);
    return r;
}

/* Files alone have locks here: a pipe, a socket or a directory answers as a file that supports none. */
static bool lockable(const espix_um_fd_t *e)
{
    return e->kind == ESPIX_UM_FD_FILE && !espix_pipe_is(e->kfd);
}

static int32_t um_sys_flock(um_call_t *c)
{
    const espix_um_fd_t *const e = um_fd_get(c->p, c->a[0]);
    const uint32_t op = c->a[1] & ~LX_LOCK_NB;
    if (e == NULL) {
        return -EBADF;
    }
    if (!lockable(e) || (op != LX_LOCK_SH && op != LX_LOCK_EX && op != LX_LOCK_UN)) {
        return -EINVAL;
    }
    const espix_fs_lock_t l = {
        .type  = (op == LX_LOCK_EX) ? ESPIX_LOCK_EXCLUSIVE : (op == LX_LOCK_SH) ? ESPIX_LOCK_SHARED : ESPIX_LOCK_NONE,
        .whole = true, .pid = -1,
    };
    return lock_set(c, e, &l, !(c->a[1] & LX_LOCK_NB));
}

static int32_t fcntl_lock(um_call_t *c, const espix_um_fd_t *e, uint32_t cmd)
{
    const bool ofd = cmd >= LX_F_OFD_GETLK, test = cmd == LX_F_GETLK || cmd == LX_F_OFD_GETLK;
    struct espix_flock f;
    int32_t r = espix_um_copyin(c->p->as, &f, c->a[2], sizeof(f));
    if (r < 0) {
        return r;
    }
    if (!lockable(e) || f.type < LX_F_RDLCK || f.type > LX_F_UNLCK || (test && f.type == LX_F_UNLCK) ||
        (ofd && f.pid != 0)) {
        return -EINVAL;
    }
    espix_fs_lock_t l = {
        .type    = (f.type == LX_F_WRLCK) ? ESPIX_LOCK_EXCLUSIVE : (f.type == LX_F_RDLCK) ? ESPIX_LOCK_SHARED : ESPIX_LOCK_NONE,
        .whence  = f.whence, .start = f.start, .len = f.len,
        .process = ofd ? NULL : c->p, .pid = ofd ? -1 : c->t->slot->info.pid,
    };
    if (!test) {
        return lock_set(c, e, &l, cmd == LX_F_SETLKW || cmd == LX_F_OFD_SETLKW);
    }
    if ((r = espix_fs_lock_test(e->kfd, &l)) < 0) {
        return r;
    }
    f.type = (l.type == ESPIX_LOCK_NONE) ? LX_F_UNLCK : (l.type == ESPIX_LOCK_EXCLUSIVE) ? LX_F_WRLCK : LX_F_RDLCK;
    if (l.type != ESPIX_LOCK_NONE) {
        f.whence = SEEK_SET;
        f.start  = l.start;
        f.len    = l.len;
        f.pid    = l.pid;
    }
    return espix_um_copyout(c->p->as, c->a[2], &f, sizeof(f));
}

static int32_t um_sys_fcntl(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const int cmd = (int)c->a[1];
    const uint32_t arg = c->a[2];
    if (e == NULL) {
        return -EBADF;
    }
    switch (cmd) {
    case F_DUPFD:
    case LX_F_DUPFD_CLOEXEC:
        return (arg >= ESPIX_UM_FDS) ? -EINVAL : fd_dup_from(c->p, e, arg, cmd == LX_F_DUPFD_CLOEXEC);
    case F_GETFD:
        return e->cloexec ? FD_CLOEXEC : 0;
    case F_SETFD:
        e->cloexec = (arg & FD_CLOEXEC) != 0;
        return 0;
    case F_GETFL:
    case F_SETFL:
        if (e->kind == ESPIX_UM_FD_SOCK) {
            return um_sock_fcntl(c, c->a[0], cmd, arg);
        }
        if (cmd == F_SETFL) {
            return (e->kind == ESPIX_UM_FD_FILE) ? um_kret(fcntl(e->kfd, F_SETFL, lx_open_in(arg))) : 0;
        }
        if (e->kind == ESPIX_UM_FD_FILE) {
            const int fl = fcntl(e->kfd, F_GETFL);
            return (fl < 0) ? -errno : (int32_t)lx_open_out(fl);
        }
        return (e->kind != ESPIX_UM_FD_STD || e->std == 0) ? O_RDONLY : (e->std == ESPIX_UM_TTY) ? O_RDWR : O_WRONLY;
    case LX_F_GETLK:
    case LX_F_SETLK:
    case LX_F_SETLKW:
    case LX_F_OFD_GETLK:
    case LX_F_OFD_SETLK:
    case LX_F_OFD_SETLKW:
        return fcntl_lock(c, e, (uint32_t)cmd);
    default:
        return -EINVAL;
    }
}

static int32_t um_sys_getdents64(um_call_t *c)
{
    espix_um_fd_t *e = um_fd_get(c->p, c->a[0]);
    const uint32_t uva = c->a[1], len = c->a[2];
    if (e == NULL) {
        return -EBADF;
    }
    if (e->kind != ESPIX_UM_FD_DIR) {
        return -ENOTDIR;
    }
    uint32_t done = 0;
    for (;;) {
        const long at = telldir(e->dir);
        errno = 0;
        const struct dirent *de = readdir(e->dir);
        if (de == NULL) {
            if (errno != 0 && done == 0) {
                return -errno;
            }
            break;
        }
        const size_t name = strlen(de->d_name) + 1;
        const uint32_t reclen = (uint32_t)((offsetof(struct espix_dirent, name) + name + 7) & ~7u);
        if (done + reclen > len) {
            seekdir(e->dir, at);
            if (done == 0) {
                return -EINVAL;
            }
            break;
        }
        uint64_t rec[(offsetof(struct espix_dirent, name) + sizeof(de->d_name) + 7) / 8] = { 0 };
        struct espix_dirent *d = (struct espix_dirent *)rec;
        d->ino    = espix_fs_entry_ino(e->dir, de);
        d->off    = telldir(e->dir);
        d->reclen = (uint16_t)reclen;
        d->type   = lx_dirent_type(de->d_type);
        memcpy(d->name, de->d_name, name);
        const int r = espix_um_copyout(c->p->as, uva + done, rec, reclen);
        if (r < 0) {
            return r;
        }
        done += reclen;
    }
    return (int32_t)done;
}

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

/* The processor time of the caller's process, or of its thread. */
static uint64_t own_cpu_us(const um_call_t *c, bool thread)
{
    taskYIELD();        /* FreeRTOS counts a stretch of running when it ends */
    return thread ? espix_task_cpu_us(NULL) : espix_proc_cpu_us(c->t->slot);
}

static int32_t um_sys_clock_gettime(um_call_t *c)
{
    clockid_t clk;
    struct timespec ts;
    if (c->a[0] == LX_CLOCK_PROCESS_CPUTIME_ID || c->a[0] == LX_CLOCK_THREAD_CPUTIME_ID) {
        const uint64_t us = own_cpu_us(c, c->a[0] == LX_CLOCK_THREAD_CPUTIME_ID);
        ts = (struct timespec){ .tv_sec = (time_t)(us / 1000000), .tv_nsec = (long)(us % 1000000) * 1000 };
    } else if (!lx_clock(c->a[0], &clk)) {
        return -EINVAL;
    } else if (clock_gettime(clk, &ts) != 0) {
        return -errno;
    }
    const struct espix_timespec e = { .sec = ts.tv_sec, .nsec = (int32_t)ts.tv_nsec };
    return espix_um_copyout(c->p->as, c->a[1], &e, sizeof(e));
}

/* Root's, as CAP_SYS_TIME is; only the wall clock can be set. */
static int32_t um_sys_clock_settime(um_call_t *c)
{
    if (c->a[0] != 0) {
        return -EINVAL;
    }
    struct espix_timespec u;
    const int32_t r = espix_um_copyin(c->p->as, &u, c->a[1], sizeof(u));
    if (r < 0) {
        return r;
    }
    if (u.sec < 0 || u.nsec < 0 || u.nsec >= 1000000000) {
        return -EINVAL;
    }
    if (c->t->slot->info.uid != 0) {
        return -EPERM;
    }
    return (espix_time_set((time_t)u.sec) == ESP_OK) ? 0 : -EINVAL;
}

static int32_t um_sys_clock_nanosleep(um_call_t *c)
{
    clockid_t clk;
    struct espix_timespec u;
    int32_t r = espix_um_copyin(c->p->as, &u, c->a[2], sizeof(u));
    if (r < 0) {
        return r;
    }
    if (!lx_clock(c->a[0], &clk)) {
        return -EINVAL;
    }
    struct timespec req = { .tv_sec = (time_t)u.sec, .tv_nsec = u.nsec }, rem = { 0 };
    const bool abs = (c->a[1] & LX_TIMER_ABSTIME) != 0;
    if (abs) {
        struct timespec now;
        if (u.nsec < 0 || u.nsec >= 1000000000 || clock_gettime(clk, &now) != 0) {
            return -EINVAL;
        }
        req.tv_sec  -= now.tv_sec;
        req.tv_nsec -= now.tv_nsec;
        if (req.tv_nsec < 0) {
            req.tv_nsec += 1000000000;
            req.tv_sec--;
        }
        if (req.tv_sec < 0) {
            return 0;
        }
    }
    r = um_kret(espix_abi_nanosleep(&req, &rem));
    if (r == -EINTR && !abs && c->a[3] != 0) {
        const struct espix_timespec left = { .sec = rem.tv_sec, .nsec = (int32_t)rem.tv_nsec };
        espix_um_copyout(c->p->as, c->a[3], &left, sizeof(left));
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* Processes                                                           */
/* ------------------------------------------------------------------ */

static int32_t um_sys_exit_group(um_call_t *c)
{
#if CONFIG_ESPIX_UMODE
    if (c->p->as != NULL) {
        espix_um_exit_group(c->t, (int)c->a[0]);
    }
#endif
    espix_proc_exit((int)c->a[0]);
}

/* A thread's end. Without an MMU an app's threads end in pthread_exit(), and this is the process's. */
static int32_t um_sys_exit(um_call_t *c)
{
#if CONFIG_ESPIX_UMODE
    if (c->p->as != NULL) {
        espix_um_thread_exit(c->t, (int)c->a[0]);
    }
#endif
    return um_sys_exit_group(c);
}

/* ------------------------------------------------------------------ */
/* Threads                                                             */
/* ------------------------------------------------------------------ */

#if CONFIG_ESPIX_UMODE
#define CLONE_THREAD_SET (ESPIX_CLONE_VM | ESPIX_CLONE_FS | ESPIX_CLONE_FILES | ESPIX_CLONE_SIGHAND | ESPIX_CLONE_THREAD)
#define CLONE_TID_SET    (ESPIX_CLONE_SETTLS | ESPIX_CLONE_PARENT_SETTID | ESPIX_CLONE_CHILD_SETTID | \
                          ESPIX_CLONE_CHILD_CLEARTID | ESPIX_CLONE_SYSVSEM | ESPIX_CLONE_DETACHED)

/* What fork(), vfork() and pthread_create() ask for; no other sharing. */
static int32_t um_sys_clone(um_call_t *c)
{
    const uint32_t flags = c->a[0] & ~0xffu, stack = c->a[1];
    if ((flags & CLONE_THREAD_SET) == CLONE_THREAD_SET) {
        if (flags & ~(CLONE_THREAD_SET | CLONE_TID_SET)) {
            return -EINVAL;
        }
        return espix_um_thread_create(c->t, (const RvExcFrame *)c->f, stack,
                                      (flags & ESPIX_CLONE_SETTLS) ? &c->a[3] : NULL,
                                      (flags & ESPIX_CLONE_PARENT_SETTID) ? c->a[2] : 0,
                                      (flags & ESPIX_CLONE_CHILD_SETTID) ? c->a[4] : 0,
                                      (flags & ESPIX_CLONE_CHILD_CLEARTID) ? c->a[4] : 0);
    }
    const bool vfork = flags == (ESPIX_CLONE_VM | ESPIX_CLONE_VFORK);
    if ((flags != 0 && !vfork) || (c->a[0] & 0xff) != SIGCHLD) {
        return -EINVAL;
    }
    return espix_um_fork(c->t, (const RvExcFrame *)c->f, stack, vfork);
}

static int32_t um_sys_set_robust_list(um_call_t *c)
{
    if (c->a[1] != sizeof(struct espix_robust_list)) {
        return -EINVAL;
    }
    c->t->robust = c->a[0];
    return 0;
}

static int32_t um_sys_get_robust_list(um_call_t *c)
{
    const uint32_t len = sizeof(struct espix_robust_list);
    if (c->a[0] != 0 && (espix_pid_t)c->a[0] != c->t->tid) {
        return -EPERM;
    }
    const int32_t r = espix_um_copyout(c->p->as, c->a[1], &c->t->robust, sizeof(c->t->robust));
    return (r != 0) ? r : espix_um_copyout(c->p->as, c->a[2], &len, sizeof(len));
}

static int32_t um_sys_set_tid_address(um_call_t *c)
{
    c->t->clear_tid = c->a[0];
    return (int32_t)c->t->tid;
}

/* FreeRTOS runs every thread by its priority, equals in turn, which is SCHED_RR: SCHED_OTHER stands for the process's own. */
static int32_t sched_set(um_call_t *c, uint32_t policy, uint32_t uprio)
{
    int prio;
    const int32_t r = espix_um_copyin(c->p->as, &prio, uprio, sizeof(prio));
    if (r != 0) {
        return r;
    }
    if (policy == LX_SCHED_OTHER) {
        if (prio != 0) {
            return -EINVAL;
        }
        prio = CONFIG_ESPIX_PROC_PRIORITY;
    } else if (policy != LX_SCHED_FIFO && policy != LX_SCHED_RR) {
        return -EINVAL;
    }
    const espix_pid_t tid = (c->a[0] != 0) ? (espix_pid_t)c->a[0] : c->t->tid;
    return espix_proc_thread_setprio(c->t->slot, tid, prio);
}

static int32_t um_sys_sched_setscheduler(um_call_t *c) { return sched_set(c, c->a[1], c->a[2]); }
static int32_t um_sys_sched_setparam(um_call_t *c)     { return sched_set(c, LX_SCHED_RR, c->a[1]); }

static int32_t sched_prio(um_call_t *c)
{
    return espix_proc_thread_getprio(c->t->slot, (c->a[0] != 0) ? (espix_pid_t)c->a[0] : c->t->tid);
}

static int32_t um_sys_sched_getscheduler(um_call_t *c)
{
    const int32_t r = sched_prio(c);
    return (r < 0) ? r : LX_SCHED_RR;
}

static int32_t um_sys_sched_getparam(um_call_t *c)
{
    const int32_t prio = sched_prio(c);
    return (prio < 0) ? prio : espix_um_copyout(c->p->as, c->a[1], &prio, sizeof(prio));
}

#endif

static int32_t prio_limit(uint32_t policy, int limit)
{
    return (policy == LX_SCHED_OTHER) ? 0 : (policy == LX_SCHED_FIFO || policy == LX_SCHED_RR) ? limit : -EINVAL;
}

static int32_t um_sys_sched_get_priority_max(um_call_t *c) { return prio_limit(c->a[0], ESPIX_THREAD_PRIO_MAX); }
static int32_t um_sys_sched_get_priority_min(um_call_t *c) { return prio_limit(c->a[0], ESPIX_THREAD_PRIO_MIN); }

static int32_t um_sys_sched_getaffinity(um_call_t *c)
{
    const uint32_t mask = (1u << portNUM_PROCESSORS) - 1;
    if (c->a[1] < sizeof(mask) || (c->a[1] % sizeof(mask)) != 0) {
        return -EINVAL;
    }
    const int32_t r = espix_um_copyout(c->p->as, c->a[2], &mask, sizeof(mask));
    return (r == 0) ? (int32_t)sizeof(mask) : r;
}

/* What espix holds a process to; setting one to what it is succeeds, as a shell's ulimit does. */
static int32_t um_sys_prlimit64(um_call_t *c)
{
    enum { LX_RLIMIT_STACK = 3, LX_RLIMIT_CORE = 4, LX_RLIMIT_NOFILE = 7, LX_RLIMITS = 16 };
    if (c->a[1] >= LX_RLIMITS) {
        return -EINVAL;
    }
    if (c->a[0] != 0 && c->a[0] != (uint32_t)c->t->slot->info.pid) {
        return -ESRCH;
    }
    uint64_t have[2] = { ~0ull, ~0ull };
    switch (c->a[1]) {
    case LX_RLIMIT_STACK:  have[0] = 8u * 1024 * 1024;       break;
    case LX_RLIMIT_CORE:   have[0] = have[1] = 0;            break;
    case LX_RLIMIT_NOFILE: have[0] = have[1] = ESPIX_UM_FDS; break;
    }
    if (c->a[2] != 0) {
        uint64_t to[2];
        const int32_t r = espix_um_copyin(c->p->as, to, c->a[2], sizeof(to));
        if (r != 0 || to[0] != have[0] || to[1] != have[1]) {
            return (r != 0) ? r : (to[0] > to[1]) ? -EINVAL : -EPERM;
        }
    }
    return (c->a[3] != 0) ? espix_um_copyout(c->p->as, c->a[3], have, sizeof(have)) : 0;
}

static int32_t um_sys_gettid(um_call_t *c)
{
    /* Without an address space an app's other threads share the main one's state; which that is, vfork may have changed. */
    const bool own = c->p->as != NULL || c->t->slot->info.task == xTaskGetCurrentTaskHandle();
    return own ? (int32_t)c->t->tid : espix_app_tid();
}

static int32_t um_sys_sched_yield(um_call_t *c)
{
    (void)c;
    taskYIELD();
    return 0;
}

static int32_t um_sys_futex(um_call_t *c)
{
    const uint32_t op = c->a[1];
    switch (op & ~ESPIX_FUTEX_PRIVATE) {
    case ESPIX_FUTEX_WAIT:
    case ESPIX_FUTEX_WAIT_OWNER: {
        int64_t us = -1;
        if (c->a[3] != 0) {
            struct espix_timespec ts;
            const int r = espix_um_copyin(c->p->as, &ts, c->a[3], sizeof(ts));
            if (r < 0) {
                return r;
            }
            if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) {
                return -EINVAL;
            }
            us = ts.sec * 1000000 + ts.nsec / 1000;
        }
        return espix_um_futex_wait(c->p, c->a[0], op, c->a[2], us);
    }
    case ESPIX_FUTEX_WAKE:
        return espix_um_futex_wake(c->p, c->a[0], op, (int32_t)c->a[2], 0, 0);
    case ESPIX_FUTEX_REQUEUE:
        return espix_um_futex_wake(c->p, c->a[0], op, (int32_t)c->a[2], (int32_t)c->a[3], c->a[4]);
    default:
        return -ENOSYS;
    }
}

static int32_t um_sys_getcpu(um_call_t *c)
{
    const uint32_t cpu = (uint32_t)esp_cpu_get_core_id(), node = 0;
    int32_t r = (c->a[0] != 0) ? espix_um_copyout(c->p->as, c->a[0], &cpu, sizeof(cpu)) : 0;
    if (r == 0 && c->a[1] != 0) {
        r = espix_um_copyout(c->p->as, c->a[1], &node, sizeof(node));
    }
    return r;
}

/* The CPU time of the process so far, all of it as user time; nothing is kept of its ended children's. */
static int32_t um_sys_times(um_call_t *c)
{
    const uint32_t tms[4] = { (uint32_t)(own_cpu_us(c, false) / 10000) };
    const int32_t r = (c->a[0] != 0) ? espix_um_copyout(c->p->as, c->a[0], tms, sizeof(tms)) : 0;
    return (r != 0) ? r : (int32_t)((esp_timer_get_time() / 10000) & INT32_MAX);
}

static int32_t um_sys_getpid(um_call_t *c)  { (void)c; return espix_abi_getpid(); }
static int32_t um_sys_getppid(um_call_t *c) { (void)c; return espix_abi_getppid(); }
static int32_t um_sys_getuid(um_call_t *c)  { (void)c; return (int32_t)getuid(); }
static int32_t um_sys_geteuid(um_call_t *c) { (void)c; return (int32_t)geteuid(); }
static int32_t um_sys_getgid(um_call_t *c)  { (void)c; return (int32_t)getgid(); }
static int32_t um_sys_getegid(um_call_t *c) { (void)c; return (int32_t)getegid(); }

/* The supplementary groups, as 32-bit ids: the count, or only that when size is 0. */
static int32_t um_sys_getgroups(um_call_t *c)
{
    const espix_proc_info_t *const in = &c->t->slot->info;
    const int32_t size = (int32_t)c->a[0];
    if (size < 0 || (size > 0 && size < in->ngroups)) {
        return -EINVAL;
    }
    if (size == 0) {
        return in->ngroups;
    }
    uint32_t list[ESPIX_NGROUPS_MAX];
    for (int i = 0; i < in->ngroups; i++) {
        list[i] = in->groups[i];
    }
    return (espix_um_copyout(c->p->as, c->a[1], list, in->ngroups * sizeof(list[0])) < 0) ? -EFAULT
                                                                                        : in->ngroups;
}

_Static_assert(ESPIX_SYS_NGROUPS_MAX == ESPIX_NGROUPS_MAX, "sysconf(_SC_NGROUPS_MAX) is the kernel's");

static int32_t um_sys_setuid(um_call_t *c) { return espix_proc_setuid(c->a[0]); }
static int32_t um_sys_setgid(um_call_t *c) { return espix_proc_setgid(c->a[0]); }

/* Linux's order: whether the caller may, then the size, then the list. */
static int32_t um_sys_setgroups(um_call_t *c)
{
    const int32_t n = (int32_t)c->a[0];
    if (c->t->slot->info.uid != 0 || n < 0 || n > ESPIX_NGROUPS_MAX) {
        return espix_proc_setgroups(n, NULL);
    }
    uint32_t list[ESPIX_NGROUPS_MAX];
    if (n > 0 && espix_um_copyin(c->p->as, list, c->a[1], (size_t)n * sizeof(list[0])) < 0) {
        return -EFAULT;
    }
    return espix_proc_setgroups(n, list);
}

/* capget(): uid 0 holds every capability, as Linux's root does, and anyone else none; Linux's versions and errors. */
#define CAP_V1   0x19980330u
#define CAP_V2   0x20071026u
#define CAP_V3   0x20080522u
#define CAP_LAST 40             /* CAP_CHECKPOINT_RESTORE */
static int32_t um_sys_capget(um_call_t *c)
{
    uint32_t hdr[2];            /* version, pid */
    if (espix_um_copyin(c->p->as, hdr, c->a[0], sizeof(hdr)) < 0) {
        return -EFAULT;
    }
    if (hdr[0] != CAP_V1 && hdr[0] != CAP_V2 && hdr[0] != CAP_V3) {
        const uint32_t v3 = CAP_V3;     /* the version the caller should ask with */
        return (espix_um_copyout(c->p->as, c->a[0], &v3, sizeof(v3)) < 0) ? -EFAULT : -EINVAL;
    }
    const int32_t pid = (int32_t)hdr[1];
    if (pid < 0) {
        return -EINVAL;
    }
    uint16_t uid = c->t->slot->info.uid;
    if (pid != 0 && pid != (int32_t)c->t->slot->info.pid) {
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        const espix_proc_slot_t *const s = espix_proc_find((espix_pid_t)pid);
        const bool found = (s != NULL);
        if (found) {
            uid = s->info.uid;
        }
        xSemaphoreGive(g_espix_proc_lock);
        if (!found) {
            return -ESRCH;
        }
    }
    if (c->a[1] == 0) {
        return 0;               /* a probe of the version alone */
    }
    uint32_t data[2][3] = { { 0 } };     /* each word: effective, permitted, inheritable */
    if (uid == 0) {
        data[0][0] = data[0][1] = 0xFFFFFFFFu;
        data[1][0] = data[1][1] = (1u << (CAP_LAST - 31)) - 1u;
    }
    const size_t words = (hdr[0] == CAP_V1) ? 1 : 2;
    return (espix_um_copyout(c->p->as, c->a[1], data, words * sizeof(data[0])) < 0) ? -EFAULT : 0;
}
static int32_t um_sys_getsid(um_call_t *c)  { return um_kret(espix_abi_getsid((pid_t)c->a[0])); }
static int32_t um_sys_kill(um_call_t *c)    { return um_kret(espix_abi_kill((pid_t)c->a[0], (int)c->a[1])); }

static int32_t um_sys_memfd_create(um_call_t *c)
{
    char name[250];
    const uint32_t flags = c->a[1];
    const int r = (flags & ~(LX_MFD_CLOEXEC | LX_MFD_ALLOW_SEALING | LX_MFD_EXEC)) ? -EINVAL
                : espix_um_strin(c->p->as, name, c->a[0], sizeof(name));
    if (r < 0) {
        return (r == -ENAMETOOLONG) ? -EINVAL : r;
    }
    const int kfd = espix_fs_memfile();
    return (kfd < 0) ? -errno : um_fd_add(c->p, kfd, (flags & LX_MFD_CLOEXEC) != 0);
}

static int32_t um_sys_pipe2(um_call_t *c)
{
    const uint32_t flags = c->a[1];
    if (flags & ~(LX_O_NONBLOCK | LX_O_CLOEXEC)) {
        return -EINVAL;
    }
    int k[2];
    if (espix_pipe(k, lx_open_in(flags & LX_O_NONBLOCK)) != 0) {
        return -errno;
    }
    const bool cloexec = (flags & LX_O_CLOEXEC) != 0;
    const int32_t n[2] = { um_fd_add(c->p, k[0], cloexec), um_fd_add(c->p, k[1], cloexec) };
    const int32_t r = (n[0] < 0) ? n[0] : (n[1] < 0) ? n[1] : espix_um_copyout(c->p->as, c->a[0], n, sizeof(n));
    for (int i = 0; r != 0 && i < 2; i++) {
        if (n[i] >= 0) {
            (void)um_fd_close(c->p, (uint32_t)n[i]);
        }
    }
    return r;
}

/* A child's end, or with WSTOPPED its stop; never one still running, so WCONTINUED has nothing to add. */
static int32_t um_sys_waitid(um_call_t *c)
{
    const uint32_t opt = c->a[3];
    const int32_t id = (int32_t)c->a[1];
    if (!(opt & LX_WEXITED) || (opt & ~(LX_WNOHANG | LX_WSTOPPED | LX_WEXITED | LX_WCONTINUED | ESPIX_WNOWAIT)) || c->a[4] != 0 ||
        c->a[0] > LX_P_PGID || (c->a[0] == LX_P_PID && id <= 0) || (c->a[0] == LX_P_PGID && id < 0)) {
        return -EINVAL;
    }
    const pid_t want = (c->a[0] == LX_P_ALL) ? -1 : (c->a[0] == LX_P_PID) ? id : -id;
    int st = 0;
    const int32_t pid = espix_proc_waitpid(want, &st, ((opt & LX_WNOHANG) ? WNOHANG : 0) | (opt & ESPIX_WNOWAIT) |
                                                      ((opt & LX_WSTOPPED) ? WUNTRACED : 0));
    if (pid < 0 || c->a[2] == 0) {
        return MIN(pid, 0);
    }
    struct espix_siginfo in = { 0 };
    if (pid > 0) {
        in = (struct espix_siginfo){ .signo = SIGCHLD, .pid = pid, .uid = c->t->slot->info.uid };
        in.code   = WIFSTOPPED(st) ? LX_CLD_STOPPED : WIFSIGNALED(st) ? LX_CLD_KILLED : LX_CLD_EXITED;
        in.status = WIFSTOPPED(st) ? WSTOPSIG(st) : WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st);
    }
    return espix_um_copyout(c->p->as, c->a[2], &in, sizeof(in));
}

static int32_t um_sys_setsid(um_call_t *c)  { (void)c; return espix_proc_setsid(); }
static int32_t um_sys_setpgid(um_call_t *c) { return espix_proc_setpgid((pid_t)c->a[0], (pid_t)c->a[1]); }
static int32_t um_sys_getpgid(um_call_t *c) { return espix_proc_getpgid((pid_t)c->a[0]); }
static int32_t um_sys_prctl(um_call_t *c)
{
    char name[16] = "";
    char *const is = c->t->slot->info.name;
    if (c->a[0] == ESPIX_PR_GET_NAME) {
        strlcpy(name, is, sizeof(name));
        return espix_um_copyout(c->p->as, c->a[1], name, sizeof(name));
    }
    if (c->a[0] != ESPIX_PR_SET_NAME) {
        return -EINVAL;
    }
    const int n = espix_um_strin(c->p->as, name, c->a[1], sizeof(name));
    if (n < 0 && n != -ENAMETOOLONG) {
        return n;
    }
    name[sizeof(name) - 1] = '\0';
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    strlcpy(is, name, ESPIX_PROC_NAME_MAX);
    xSemaphoreGive(g_espix_proc_lock);
    return 0;
}

static int32_t um_sys_umask(um_call_t *c)   { return espix_proc_umask_set((int)c->a[0]); }
/* Without an MMU, two calls around libespix's setjmp: the child's state with a resume point, then the child on this task. */
static int32_t um_sys_vfork(um_call_t *c)
{
    if (!um_nommu(c)) {
        return -ENOSYS;
    }
    return (c->a[0] == 0) ? espix_posix_vfork_prepare(c->t) : espix_posix_vfork_enter(c->t, c->a[0]);
}


/* A NULL-terminated array of strings from the app, packed as copy_argv packs one: the pointers, then the strings. */
static int32_t vec_in(um_call_t *c, uint32_t uvec, char ***out, int *count, size_t *room)
{
    char **v = NULL;
    int n = 0;
    for (uint32_t i = 0;; i++) {
        uint32_t ustr = 0;
        if (uvec != 0 && espix_um_copyin(c->p->as, &ustr, uvec + i * 4, 4) != 0) {
            free(v);
            return -EFAULT;
        }
        char **const nv = espix_realloc(v, (size_t)(n + 1) * sizeof(char *));
        if (nv == NULL) {
            free(v);
            return -ENOMEM;
        }
        v = nv;
        if (uvec == 0 || ustr == 0) {
            v[n] = NULL;
            break;
        }
        char tmp[ESPIX_PATH_MAX];
        int len = espix_um_strin(c->p->as, tmp, ustr, sizeof(tmp));
        char *s = NULL;
        if (len == -ENAMETOOLONG) {
            /* Longer than a path: measured, then copied whole. */
            size_t cap = 2 * sizeof(tmp);
            for (;;) {
                s = espix_malloc(cap);
                len = (s != NULL) ? espix_um_strin(c->p->as, s, ustr, cap) : -ENOMEM;
                if (len != -ENAMETOOLONG || cap >= *room) {
                    break;
                }
                free(s);
                s = NULL;
                cap *= 2;
            }
        } else if (len >= 0) {
            s = espix_malloc((size_t)len + 1);
            if (s != NULL) {
                memcpy(s, tmp, (size_t)len + 1);
            } else {
                len = -ENOMEM;
            }
        }
        if (len < 0 || (size_t)len + 1 > *room) {
            free(s);
            for (int j = 0; j < n; j++) {
                free(v[j]);
            }
            free(v);
            return (len == -ENAMETOOLONG || len >= 0) ? -E2BIG : len;
        }
        *room -= (size_t)len + 1;
        v[n++] = s;
    }
    *out = v;
    *count = n;
    return 0;
}

static void vec_free(char **v)
{
    for (int i = 0; v != NULL && v[i] != NULL; i++) {
        free(v[i]);
    }
    free(v);
}

static int32_t um_sys_execve(um_call_t *c)
{
    char path[ESPIX_PATH_MAX];
    int32_t r = path_in(c, c->a[0], path);
    if (r < 0) {
        return r;
    }
    /* BusyBox runs its applets through /proc/self/exe: the process is the program's, not the link's. */
    if (strncmp(path, "/proc/", 6) == 0 && espix_fs_real(path, path, sizeof(path)) != 0) {
        return -errno;
    }
    char **argv = NULL, **envp = NULL;
    int argc = 0, envc = 0;
    size_t room = 64 * 1024;
    r = vec_in(c, c->a[1], &argv, &argc, &room);
    if (r == 0) {
        r = vec_in(c, c->a[2], &envp, &envc, &room);
    }
    if (r == 0) {
#if CONFIG_ESPIX_UMODE
        r = um_nommu(c) ? espix_posix_exec_prepare(c->t, path, argc, argv, envp)
                        : espix_um_exec_prepare(c->t, path, argc, argv, envp);
#else
        r = espix_posix_exec_prepare(c->t, path, argc, argv, envp);
#endif
    }
    vec_free(argv);
    vec_free(envp);
    if (r == 0) {
#if CONFIG_ESPIX_UMODE
        if (!um_nommu(c)) {
            espix_um_exec_go(c->t);
        }
#endif
        espix_posix_exec_go(c->t);
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* Signals (umode_sig.c, and abi_signal.c without an MMU)              */
/* ------------------------------------------------------------------ */

#define SIGSET_LEN 8u        /* the sigsetsize every caller names */

static int32_t set_in(um_call_t *c, uint32_t uva, espix_sigmask_t *set)
{
    return espix_um_copyin(c->p->as, set, uva, sizeof(*set));
}

static int32_t set_out(um_call_t *c, uint32_t uva, espix_sigmask_t set)
{
    return espix_um_copyout(c->p->as, uva, &set, sizeof(set));
}

static int32_t um_sys_rt_sigaction(um_call_t *c)
{
    struct espix_sigaction u;
    espix_sigact_t act, old;
    if (c->a[3] != SIGSET_LEN) {
        return -EINVAL;
    }
    int32_t r = (c->a[1] != 0) ? espix_um_copyin(c->p->as, &u, c->a[1], sizeof(u)) : 0;
    if (r != 0) {
        return r;
    }
    if (c->a[1] != 0) {
        act = (espix_sigact_t){ .handler = (void (*)(int))(uintptr_t)u.handler, .flags = u.flags,
                                .mask = u.mask };
    }
    r = espix_sig_action(c->t, (int)c->a[0], c->a[1] ? &act : NULL, &old);
    if (r != 0 || c->a[2] == 0) {
        return r;
    }
    u = (struct espix_sigaction){ .handler = (uint32_t)(uintptr_t)old.handler, .flags = old.flags,
                                  .mask = old.mask };
    return espix_um_copyout(c->p->as, c->a[2], &u, sizeof(u));
}

static int32_t um_sys_rt_sigprocmask(um_call_t *c)
{
    espix_sigmask_t set = 0, old;
    int32_t r = (c->a[3] != SIGSET_LEN) ? -EINVAL : (c->a[1] != 0) ? set_in(c, c->a[1], &set) : 0;
    if (r == 0) {
        r = espix_sig_procmask(c->t, (int)c->a[0], c->a[1] ? &set : NULL, &old);
    }
    return (r != 0 || c->a[2] == 0) ? r : set_out(c, c->a[2], old);
}

static int32_t um_sys_rt_sigpending(um_call_t *c)
{
    return (c->a[1] != SIGSET_LEN) ? -EINVAL : set_out(c, c->a[0], espix_sig_pending(c->t));
}

static int32_t um_sys_rt_sigtimedwait(um_call_t *c)
{
    espix_sigmask_t set;
    struct espix_siginfo info;
    int ms;
    int32_t r = (c->a[3] != SIGSET_LEN) ? -EINVAL : set_in(c, c->a[0], &set);
    if (r != 0 || (r = um_timeout_in(c, c->a[2], &ms)) != 0) {
        return r;
    }
    const int32_t sig = espix_sig_timedwait(c->t, set, ms, &info);
    r = (sig > 0 && c->a[1] != 0) ? espix_um_copyout(c->p->as, c->a[1], &info, sizeof(info)) : 0;
    return (r != 0) ? r : sig;
}

static int32_t um_sys_rt_sigqueueinfo(um_call_t *c)
{
    struct espix_siginfo info;
    const espix_proc_info_t *const self = &c->t->slot->info;
    const int32_t r = espix_um_copyin(c->p->as, &info, c->a[2], sizeof(info));
    if (r != 0 || (info.code >= 0 && (int32_t)c->a[0] != self->pid)) {
        return (r != 0) ? r : -EPERM;
    }
    const espix_sigfrom_t from = { info.code, self->pid, self->uid, info.status };
    const esp_err_t err = espix_proc_signal_as((espix_pid_t)c->a[0], (int)c->a[1], &from);
    return (err == ESP_OK) ? 0 : -espix_sig_errno(err);
}

static int32_t um_sys_rt_sigsuspend(um_call_t *c)
{
    espix_sigmask_t mask;
    const int32_t r = (c->a[1] != SIGSET_LEN) ? -EINVAL : set_in(c, c->a[0], &mask);
    return (r != 0) ? r : espix_sig_suspend(c->t, mask);
}

#if CONFIG_ESPIX_UMODE
static int32_t um_sys_sigaltstack(um_call_t *c)
{
    struct espix_sigstack set, old;
    int32_t r = (c->a[0] != 0) ? espix_um_copyin(c->p->as, &set, c->a[0], sizeof(set)) : 0;
    if (r == 0) {
        r = espix_um_sigaltstack(c->t, ((const RvExcFrame *)c->f)->sp, c->a[0] ? &set : NULL, &old);
    }
    return (r != 0 || c->a[1] == 0) ? r : espix_um_copyout(c->p->as, c->a[1], &old, sizeof(old));
}
#endif

/* To a thread of the calling process, or a whole process by its pid. Without an MMU, only the calling thread. */
static int32_t thread_kill(um_call_t *c, int32_t tid, int sig)
{
    const espix_proc_info_t *const self = &c->t->slot->info;
    const espix_sigfrom_t from = { LX_SI_TKILL, self->pid, self->uid, 0 };
    if (tid <= 0) {
        return -EINVAL;
    }
#if CONFIG_ESPIX_UMODE
    if (!um_nommu(c)) {
        const int32_t r = espix_um_tkill(c->t, (espix_pid_t)tid, sig);
        if (r != -ESRCH) {
            return r;
        }
    }
#endif
    const esp_err_t err = espix_proc_signal_as((tid == c->t->tid) ? self->pid : (espix_pid_t)tid, sig, &from);
    return (err == ESP_OK) ? 0 : -espix_sig_errno(err);
}

static int32_t um_sys_tkill(um_call_t *c)  { return thread_kill(c, (int32_t)c->a[0], (int)c->a[1]); }
static int32_t um_sys_tgkill(um_call_t *c) { return thread_kill(c, (int32_t)c->a[1], (int)c->a[2]); }

/* espix_um_kentry() takes it before the table: it returns into the frame, not with a result. */
static int32_t um_sys_rt_sigreturn(um_call_t *c)
{
    (void)c;
    return -ENOSYS;
}

static int32_t itimer(um_call_t *c, uint32_t unew, uint32_t uold)
{
    struct espix_itimerval u;
    struct itimerval nv = { 0 }, ov;
    int32_t r = (unew != 0) ? espix_um_copyin(c->p->as, &u, unew, sizeof(u)) : 0;
    if (r != 0) {
        return r;
    }
    if (unew != 0) {
        if (u.interval.sec < 0 || u.interval.usec < 0 || u.interval.usec >= 1000000 ||
            u.value.sec < 0 || u.value.usec < 0 || u.value.usec >= 1000000) {
            return -EINVAL;
        }
        nv.it_interval = (struct timeval){ .tv_sec = u.interval.sec, .tv_usec = u.interval.usec };
        nv.it_value    = (struct timeval){ .tv_sec = u.value.sec, .tv_usec = u.value.usec };
    }
    r = um_kret(espix_abi_setitimer((int)c->a[0], unew ? &nv : NULL, &ov));
    if (r < 0 || uold == 0) {
        return r;
    }
    u = (struct espix_itimerval){
        .interval = { (int32_t)ov.it_interval.tv_sec, (int32_t)ov.it_interval.tv_usec },
        .value    = { (int32_t)ov.it_value.tv_sec, (int32_t)ov.it_value.tv_usec },
    };
    return espix_um_copyout(c->p->as, uold, &u, sizeof(u));
}

static int32_t um_sys_setitimer(um_call_t *c) { return itimer(c, c->a[1], c->a[2]); }
static int32_t um_sys_getitimer(um_call_t *c) { return itimer(c, 0, c->a[1]); }

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */

#if CONFIG_ESPIX_UMODE
static int32_t um_sys_brk(um_call_t *c)
{
    return (int32_t)espix_um_brk(c->p->as, c->a[0]);
}

static uint32_t prot_flags(uint32_t prot)
{
    return ((prot & ESPIX_PROT_READ) ? PTE_R : 0) | ((prot & ESPIX_PROT_WRITE) ? PTE_R | PTE_W : 0) |
           ((prot & ESPIX_PROT_EXEC) ? PTE_X : 0);
}
#endif

/* An address a mapping call names: a page's start in U-mode; without an MMU, any block's. */
static bool map_aligned(const um_call_t *c, uint32_t addr)
{
    return um_nommu(c) || (addr & (PG - 1)) == 0;
}

static int32_t um_sys_mmap(um_call_t *c)
{
    const uint32_t addr = c->a[0], len = c->a[1], prot = c->a[2], fl = c->a[3];
    const uint32_t type = fl & ESPIX_MAP_TYPE;
    if (len == 0 || (addr & (PG - 1)) || (prot & ~7u) ||
        (type != ESPIX_MAP_SHARED && type != ESPIX_MAP_PRIVATE && type != ESPIX_MAP_SHARED_VALIDATE)) {
        return -EINVAL;
    }
    /* Without an MMU nothing can be put at an address of the app's choosing, as on Linux without one. */
    if (um_nommu(c) && (fl & (ESPIX_MAP_FIXED | ESPIX_MAP_FIXED_NOREPLACE))) {
        return -EINVAL;
    }
    int kfd = -1;
    if (!(fl & ESPIX_MAP_ANONYMOUS)) {
        const espix_um_fd_t *e = um_fd_get(c->p, c->a[4]);
        if (e == NULL) {
            return -EBADF;
        }
        if (e->kind != ESPIX_UM_FD_FILE || espix_pipe_is(e->kfd)) {
            return -ENODEV;
        }
        /* Readable, and writable too for a shared mapping that writes; a filesystem without F_GETFL is trusted. */
        const int acc = fcntl(e->kfd, F_GETFL);
        if (acc >= 0 && ((acc & O_ACCMODE) == O_WRONLY ||
                         (type != ESPIX_MAP_PRIVATE && (prot & ESPIX_PROT_WRITE) && (acc & O_ACCMODE) != O_RDWR))) {
            return -EACCES;
        }
        kfd = espix_abi_dup(e->kfd);
        if (kfd < 0) {
            return -errno;
        }
    }
    const uint64_t off = (uint64_t)c->a[5] * PG;
    if (um_nommu(c)) {
        return espix_posix_mmap(c->t, len, type != ESPIX_MAP_PRIVATE, (prot & ESPIX_PROT_WRITE) != 0, kfd, off);
    }
#if CONFIG_ESPIX_UMODE
    const int32_t r = espix_um_mmap(c->p->as, addr, len, prot_flags(prot), fl, kfd, off);
    if (r < 0 && kfd >= 0) {
        close(kfd);
    }
    return r;
#else
    return -ENOSYS;
#endif
}

static int32_t um_sys_munmap(um_call_t *c)
{
    if (!map_aligned(c, c->a[0])) {
        return -EINVAL;
    }
    if (um_nommu(c)) {
        return espix_posix_munmap(c->t, c->a[0], c->a[1]);
    }
#if CONFIG_ESPIX_UMODE
    return espix_um_munmap(c->p->as, c->a[0], c->a[1]);
#else
    return -ENOSYS;
#endif
}

/* Without an MMU a range's permissions cannot be changed, and are taken as asked where it is mapped. */
static int32_t um_sys_mprotect(um_call_t *c)
{
    if (!map_aligned(c, c->a[0]) || (c->a[2] & ~7u)) {
        return -EINVAL;
    }
    if (um_nommu(c)) {
        return espix_posix_mrange(c->t, c->a[0], c->a[1], false, false);
    }
#if CONFIG_ESPIX_UMODE
    return espix_um_mprotect(c->p->as, c->a[0], c->a[1], prot_flags(c->a[2]));
#else
    return -ENOSYS;
#endif
}

/* MS_ASYNC 1, MS_INVALIDATE 2, MS_SYNC 4: the write-back is done before it returns either way. */
static int32_t um_sys_msync(um_call_t *c)
{
    if (!map_aligned(c, c->a[0]) || (c->a[2] & ~7u) || (c->a[2] & 5) == 5) {
        return -EINVAL;
    }
    if (um_nommu(c)) {
        return espix_posix_mrange(c->t, c->a[0], c->a[1], true, false);
    }
#if CONFIG_ESPIX_UMODE
    return espix_um_msync(c->p->as, c->a[0], c->a[1]);
#else
    return -ENOSYS;
#endif
}

#if CONFIG_ESPIX_UMODE
/* Whole pages, and on both cores whatever the flags ask: fence.i does not empty this chip's instruction cache. */
static int32_t um_sys_riscv_flush_icache(um_call_t *c)
{
    const uint32_t end = c->a[1];
    if (c->a[2] & ~1u) {
        return -EINVAL;
    }
    for (uint32_t va = c->a[0] & ~(uint32_t)(PG - 1); va < end; va += PG) {
        void *const k = espix_um_user_pin(c->p->as, va, PTE_R);
        if (k == NULL) {
            return -EFAULT;
        }
        espix_um_text_sync(k);
        espix_um_user_unpin(c->p->as);
        if (va + PG < va) {
            break;
        }
    }
    return 0;
}
#endif

/* The advice that changes nothing here is taken; DONTNEED and FREE drop the pages. */
static int32_t um_sys_madvise(um_call_t *c)
{
    const uint32_t advice = c->a[2];
    if (!map_aligned(c, c->a[0]) || (advice > 4 && advice != ESPIX_MADV_FREE)) {
        return -EINVAL;
    }
    const bool drop = advice == ESPIX_MADV_DONTNEED || advice == ESPIX_MADV_FREE;
    if (um_nommu(c)) {
        return espix_posix_mrange(c->t, c->a[0], c->a[1], false, drop);
    }
#if CONFIG_ESPIX_UMODE
    return espix_um_madvise(c->p->as, c->a[0], c->a[1], drop);
#else
    return -ENOSYS;
#endif
}

/* A chunk of the vector at a time, copied out after the table's lock is let go; without an MMU all of a mapping is resident. */
static int32_t um_sys_mincore(um_call_t *c)
{
    const uint32_t start = c->a[0], npages = (c->a[1] + PG - 1) / PG;
    if (!map_aligned(c, start)) {
        return -EINVAL;
    }
    if (um_nommu(c)) {
        const int32_t r = espix_posix_mrange(c->t, start, c->a[1], false, false);
        for (uint32_t i = 0; r == 0 && i < npages; i++) {
            const uint8_t one = 1;
            if (espix_um_copyout(NULL, c->a[2] + i, &one, 1) < 0) {
                return -EFAULT;
            }
        }
        return r;
    }
#if CONFIG_ESPIX_UMODE
    uint8_t vec[256];
    for (uint32_t done = 0; done < npages;) {
        const uint32_t n = MIN(npages - done, (uint32_t)sizeof(vec));
        int32_t r = espix_um_mincore(c->p->as, start + done * PG, n, vec);
        if (r == 0) {
            r = espix_um_copyout(c->p->as, c->a[2] + done, vec, n);
        }
        if (r < 0) {
            return r;
        }
        done += n;
    }
    return 0;
#else
    return -ENOSYS;
#endif
}

/* Frames come from PSRAM, so that is the memory; there is no swap. */
static int32_t um_sys_sysinfo(um_call_t *c)
{
    uint32_t spare = 0;
#if CONFIG_ESPIX_UMODE
    spare = espix_um_frames_spare();
#endif
    const struct espix_sysinfo si = {
        .uptime   = (int32_t)(espix_uptime_us() / 1000000),
        .totalram = heap_caps_get_total_size(ESPIX_RAM),
        .freeram  = heap_caps_get_free_size(ESPIX_RAM) + spare * PG,
        .mem_unit = 1,
    };
    return espix_um_copyout(c->p->as, c->a[0], &si, sizeof(si));
}

/* ------------------------------------------------------------------ */

/* What needs an address space, or is the kernel's own API for an app without one: its threads, screen and sound. */
#define UM_MMU_ONLY(X) \
    X(CLONE, clone) X(SET_TID_ADDRESS, set_tid_address) X(RISCV_FLUSH_ICACHE, riscv_flush_icache) \
    X(SET_ROBUST_LIST, set_robust_list) X(GET_ROBUST_LIST, get_robust_list) X(BRK, brk) X(SIGALTSTACK, sigaltstack) \
    X(SCHED_SETPARAM, sched_setparam) X(SCHED_SETSCHEDULER, sched_setscheduler) \
    X(SCHED_GETPARAM, sched_getparam) X(SCHED_GETSCHEDULER, sched_getscheduler) \
    X(GFX_OPEN, gfx_open) X(GFX_CLOSE, gfx_close) X(GFX_SURFACE, gfx_surface) X(GFX_SURFACE_FMT, gfx_surface_fmt) \
    X(GFX_FREE, gfx_free) X(GFX_PRESENT, gfx_present) X(GFX_ATTACH, gfx_attach) X(GFX_EVENTS, gfx_events) \
    X(GFX_WINDOW, gfx_window) X(GFX_HINTS, gfx_hints) X(GFX_DRAW, gfx_draw) X(AUDIO_OPEN, audio_open) X(AUDIO_WRITE, audio_write) \
    X(AUDIO_CTL, audio_ctl) X(AUDIO_CLOSE, audio_close)

#if !CONFIG_ESPIX_UMODE
#define UM_NOSYS(name, lname) static int32_t um_sys_##lname(um_call_t *c) { (void)c; return -ENOSYS; }
UM_MMU_ONLY(UM_NOSYS)
#undef UM_NOSYS
#endif

/* The S31's trap reads these with the cache possibly off: internal RAM there, flash on the S3. */
#if CONFIG_ESPIX_UMODE
#define UM_TABLE DRAM_ATTR
#else
#define UM_TABLE
#endif

/* Every call's handler, dense, in the header's order; the numbers map to it through a byte each. */
_Static_assert(UM_COUNT_ <= 256, "a syscall's index is a byte");

#define UM_FN(name, lname, nr) [UM_##name] = um_sys_##lname,
static const UM_TABLE um_sys_fn s_sys[UM_COUNT_] = { ESPIX_SYSCALLS(UM_FN) };

#define UM_MMU_ENTRY(name, lname) [UM_##name] = true,
static const UM_TABLE bool s_mmu_only[UM_COUNT_] = { UM_MMU_ONLY(UM_MMU_ENTRY) };

/* Linux's numbers, up to the highest espix uses (futex_time64); espix's own from ESPIX_SYS_OWN. */
#define UM_LINUX_END (ESPIX_SYS_FUTEX + 1)
#define UM_LIN(name, lname, nr) [nr] = UM_##name,
static const UM_TABLE uint8_t s_linux[UM_LINUX_END] = { ESPIX_SYSCALLS_LINUX(UM_LIN) };
#define UM_LIN_CHECK(name, lname, nr) _Static_assert((nr) < UM_LINUX_END, #name " is past the Linux map");
ESPIX_SYSCALLS_LINUX(UM_LIN_CHECK)
#define UM_OWN(name, lname, nr) [(nr) - ESPIX_SYS_OWN] = UM_##name,
static const UM_TABLE uint8_t s_own[] = { ESPIX_SYSCALLS_OWN(UM_OWN) };

/* A number's index into s_sys, or 0. */
static inline __attribute__((always_inline)) unsigned um_index(uint32_t nr)
{
    if (nr < UM_LINUX_END) {
        return s_linux[nr];
    }
    return (nr - ESPIX_SYS_OWN < sizeof(s_own)) ? s_own[nr - ESPIX_SYS_OWN] : 0;
}

/* The call, with a line about it for strace. */
static __attribute__((noinline)) int32_t um_traced(espix_trace_t *tr, um_call_t *c, unsigned i, uint32_t nr)
{
    um_trace_begin(tr, c, i, nr);
    const int64_t at = esp_timer_get_time();
    const int32_t r = (i != 0) ? s_sys[i](c) : -ENOSYS;
    um_trace_end(tr, c, i, nr, r, (uint32_t)(esp_timer_get_time() - at));
    return r;
}

#if CONFIG_ESPIX_UMODE
IRAM_ATTR int32_t espix_um_syscall(espix_um_thread_t *t, RvExcFrame *f)
{
    um_call_t c = { .t = t, .p = t->proc, .f = f, .a = (const uint32_t *)&f->a0 };
    const unsigned i = um_index(f->a7);
    if (__builtin_expect(t->slot->trace != NULL, 0)) {
        return lx_result(um_traced(t->slot->trace, &c, i, f->a7));
    }
    return lx_result((i != 0) ? s_sys[i](&c) : -ENOSYS);
}
#endif

int32_t espix_posix_syscall(uint32_t nr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                            uint32_t a5)
{
    espix_um_thread_t *const t = espix_posix_self();
    if (t == NULL) {
        return lx_result(-ENOMEM);
    }
    const uint32_t a[6] = { a0, a1, a2, a3, a4, a5 };
    um_call_t c = { .t = t, .p = t->proc, .f = NULL, .a = a };
    unsigned i = um_index(nr);
    i = s_mmu_only[i] ? 0 : i;
    espix_trace_t *const tr = t->slot->trace;
    if (i == 0 && tr == NULL) {
        return lx_result(-ENOSYS);
    }
    const int32_t r = (tr != NULL) ? um_traced(tr, &c, i, nr) : s_sys[i](&c);
    /* The delivery point an M-mode app's calls in are: its handlers run here, on its own stack. */
    (void)espix_sigcheck_mask();
    /* A kill asks first: the task that is the process leaves here, holding nothing, as exit() does. vfork may have changed which. */
    espix_proc_slot_t *const now = espix_proc_self();
    const bool main = now != NULL && now->info.task == xTaskGetCurrentTaskHandle();
    /* Another thread of one that is ending goes no further: it is deleted, and what it would return to may be gone. */
    while (now != NULL && now->threads_end && !main) {
        vTaskSuspend(NULL);
    }
    if (main && now->stop_requested && !now->exiting) {
        if (now->term_sig == 0) {
            now->term_sig = SIGKILL;
        }
        espix_proc_exit(128 + now->term_sig);
    }
    return lx_result(r);
}
