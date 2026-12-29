/*
 * Sockets, poll and name lookup as syscalls (docs/USER-MODE.md): lwIP's calls behind the process's
 * descriptors. The app's options, flags and sockaddrs are Linux's, converted as they are read and
 * written (linux_abi.h). lwIP's socket is always non-blocking; a call the app made blocking waits
 * in espix_abi_select(), which a signal ends.
 */
#include "sdkconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include <sys/poll.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "espix_kernel.h"
#include "espix_syscall.h"
#include "espix_tty.h"
#include "espix_posix.h"
#include "espix_sigset.h"
#include "linux_abi.h"
#include "umode_sys.h"

#define PG 4096u

#define UM_OPT_MAX   64
/* Linux's struct sockaddr_storage, the most an app names an address with. */
#define LX_SOCKADDR_MAX 128u
#define UM_POLL_MAX  64

/* ------------------------------------------------------------------ */
/* References                                                          */
/* ------------------------------------------------------------------ */

/* Whose each of lwIP's sockets is, for /proc/net/tcp to say: a program's, by its number, or the kernel's own, 0. */
static EXT_RAM_BSS_ATTR struct {
    uint32_t no;
    uint16_t uid;
} s_lwip[CONFIG_LWIP_MAX_SOCKETS];

uint32_t espix_proc_sock_no(int kfd, uint16_t *uid)
{
    const unsigned i = (unsigned)(kfd - LWIP_SOCKET_OFFSET);
    *uid = (i < CONFIG_LWIP_MAX_SOCKETS && s_lwip[i].no != 0) ? s_lwip[i].uid : 0;
    return (i < CONFIG_LWIP_MAX_SOCKETS) ? s_lwip[i].no : 0;
}

static espix_um_sock_t *sock_new(int kfd, int type)
{
    espix_um_sock_t *s = calloc(1, sizeof(*s));
    if (s == NULL || lwip_fcntl(kfd, F_SETFL, O_NONBLOCK) != 0) {
        free(s);
        return NULL;
    }
    s->kfd  = kfd;
    s->refs = 1;
    s->type = type;
    s->no   = um_sock_no();
    const espix_proc_slot_t *const self = espix_proc_self();
    s_lwip[kfd - LWIP_SOCKET_OFFSET].uid = (self != NULL) ? self->info.uid : 0;
    s_lwip[kfd - LWIP_SOCKET_OFFSET].no  = s->no;
    return s;
}

int um_sock_close(espix_um_sock_t *s)
{
    const bool un = s->un != NULL;
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) != 0) {
        if (un) {
            espix_unix_collect();
        }
        return 0;
    }
    int r = 0;
    if (s->un != NULL) {
        um_tun_close(s);
        espix_unix_close(s->un);
        if (s->nl != NULL) {
            espix_unix_close(s->nl);
        }
    } else {
        s_lwip[s->kfd - LWIP_SOCKET_OFFSET].no = 0;
        r = um_kret(lwip_close(s->kfd));
    }
    free(s);
    return r;
}

/* What is behind descriptor fd, a socket or /dev/net/tun, held until um_sock_close(); NULL with *err. */
static espix_um_sock_t *chan_get(um_call_t *c, uint32_t fd, int32_t *err)
{
    espix_um_sock_t *s = NULL;
    *err = -EBADF;
    xSemaphoreTake(c->p->lock, portMAX_DELAY);
    espix_um_fd_t *e = um_fd_get(c->p, fd);
    if (e != NULL && e->kind == ESPIX_UM_FD_SOCK) {
        s = e->sock;
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    } else if (e != NULL) {
        *err = -ENOTSOCK;
    }
    xSemaphoreGive(c->p->lock);
    return s;
}

/* The same for a socket's own calls. */
static espix_um_sock_t *sock_get(um_call_t *c, uint32_t fd, int32_t *err)
{
    espix_um_sock_t *s = chan_get(c, fd, err);
    if (s != NULL && s->is_tun) {
        um_sock_close(s);
        *err = -ENOTSOCK;
        s = NULL;
    }
    return s;
}

int32_t um_sock_install(um_call_t *c, espix_um_sock_t *s, bool cloexec)
{
    const espix_um_fd_t e = { .kind = ESPIX_UM_FD_SOCK, .cloexec = cloexec, .sock = s };
    const int fd = um_fd_install(c->p, &e, 0);
    if (fd < 0) {
        um_sock_close(s);
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Waiting                                                             */
/* ------------------------------------------------------------------ */

static int64_t deadline_of(int64_t us)
{
    return (us > 0) ? esp_timer_get_time() + us : -1;
}

/*
 * A poll of lwIP's sockets in k, with the Unix sockets of `un` beside them, until `end` (-1: none). lwIP waits on a
 * semaphore it has for each thread, and a Unix socket's news and a signal give that too: a tenth of what IDF's select()
 * costs. 0 with the events set, or -EINTR.
 */
static int32_t sockets_poll(struct pollfd *k, uint32_t nfds, um_unix_poll_t *un, int64_t end)
{
    const SemaphoreHandle_t sem = (SemaphoreHandle_t)sys_thread_sem_get();
    if (sem == NULL) {
        return -ENOMEM;
    }
    for (;;) {
        espix_proc_waiter_t w;
        if (espix_proc_wait_begin(&w, sem) != 0) {
            return -EINTR;
        }
        int ms = -1;
        if (un->n > 0 && espix_unix_poll_begin(un->p, un->n, -1, sem)) {
            ms = 0;
        } else if (end >= 0) {
            /* lwIP waits a tick more than it is asked to. */
            const int64_t us = end - esp_timer_get_time();
            const int64_t tk = (us > 0) ? espix_ticks_from_us(us, configTICK_RATE_HZ, portMAX_DELAY) - 1 : -1;
            ms = (tk < 0) ? 0 : (int)MIN(MAX(tk * portTICK_PERIOD_MS, 1), 3600000);
        }
        const int  n    = lwip_poll(k, nfds, ms);
        const int  why  = errno;
        const bool came = un->n > 0 && espix_unix_poll_end(un->p, un->n);
        espix_proc_wait_end(&w);
        if (n < 0) {
            return -why;
        }
        if (n > 0 || came || (end >= 0 && esp_timer_get_time() >= end)) {
            return 0;
        }
    }
}

/* Until kfd can be read (or written), a signal is due, or the deadline passes: 0, -EINTR or -EAGAIN. */
static int32_t sock_wait(int kfd, bool out, int64_t deadline)
{
    struct pollfd  k    = { .fd = kfd, .events = out ? POLLOUT : POLLIN };
    um_unix_poll_t none = { 0 };
    const int32_t  r    = sockets_poll(&k, 1, &none, deadline);
    return (r != 0) ? r : (k.revents != 0) ? 0 : -EAGAIN;
}

/* ------------------------------------------------------------------ */
/* Addresses                                                           */
/* ------------------------------------------------------------------ */

/* lwIP takes only its own length for a family; Linux any that holds the address, a whole sockaddr_storage too. */
static int32_t addr_in(um_call_t *c, uint32_t uaddr, uint32_t len, struct sockaddr_storage *k, socklen_t *klen)
{
    if (len < sizeof(uint16_t) || len > LX_SOCKADDR_MAX) {
        return -EINVAL;
    }
    memset(k, 0, sizeof(*k));
    const int32_t r = espix_um_copyin(c->p->as, k, uaddr, MIN(len, sizeof(*k)));
    if (r != 0) {
        return r;
    }
    uint16_t family;
    memcpy(&family, k, sizeof(family));
    *klen = (family == AF_INET)  ? sizeof(struct sockaddr_in)
          : (family == AF_INET6) ? sizeof(struct sockaddr_in6) : MIN(len, sizeof(*k));
    if (len < *klen) {
        return -EINVAL;
    }
    lx_sockaddr_in(k, *klen);
    return 0;
}

/* A sockaddr out to the app: what its buffer holds, and the whole length at ulen. */
static int32_t addr_out(um_call_t *c, uint32_t uaddr, uint32_t ulen, struct sockaddr_storage *k, socklen_t klen)
{
    if (uaddr == 0 || ulen == 0) {
        return 0;
    }
    socklen_t have;
    int32_t r = espix_um_copyin(c->p->as, &have, ulen, sizeof(have));
    const socklen_t n = MIN(have, klen);
    lx_sockaddr_out(k);
    if (r == 0 && n > 0) {
        r = espix_um_copyout(c->p->as, uaddr, k, n);
    }
    return (r == 0) ? espix_um_copyout(c->p->as, ulen, &klen, sizeof(klen)) : r;
}

/* ------------------------------------------------------------------ */
/* Moving data                                                         */
/* ------------------------------------------------------------------ */

/* The errors that mean a stream can no longer be written: SIGPIPE's, unless MSG_NOSIGNAL. */
static int32_t send_failed(um_call_t *c, espix_um_sock_t *s, int err, int flags)
{
    if (s->type != SOCK_STREAM) {
        return -err;
    }
    /* lwIP says ENOTCONN for a connection that has gone; Linux says EPIPE. */
    if (err == ENOTCONN && s->connected) {
        err = EPIPE;
    }
    if ((err == EPIPE || err == ECONNRESET || err == ECONNABORTED) && !(flags & MSG_NOSIGNAL)) {
        um_raise(c, SIGPIPE);
    }
    return -err;
}

/* From kernel memory: a datagram whole, a stream's bytes until all are taken or it may not wait. */
static int32_t sock_ksend(um_call_t *c, espix_um_sock_t *s, const void *buf, uint32_t len, int flags,
                          const struct sockaddr *to, socklen_t tolen)
{
    const bool block = !s->nonblock && !(flags & MSG_DONTWAIT);
    const int kflags = (flags & ~MSG_NOSIGNAL) | MSG_DONTWAIT;
    const int64_t deadline = deadline_of(s->snd_us);
    uint32_t done = 0;
    for (;;) {
        const ssize_t n = lwip_sendto(s->kfd, (const char *)buf + done, len - done, kflags, to, tolen);
        if (n >= 0) {
            done += (uint32_t)n;
            if (s->type != SOCK_STREAM || done >= len) {
                return (int32_t)done;
            }
            continue;
        }
        int32_t r = -errno;
        if (r != -EAGAIN || !block) {
            return (done > 0) ? (int32_t)done : send_failed(c, s, -r, flags);
        }
        r = sock_wait(s->kfd, true, deadline);
        if (r != 0) {
            return (done > 0) ? (int32_t)done : r;
        }
    }
}

/* The caller's memory at uva as the kernel's, pinned: a piece a page. How many, or 0: too many, or not all of it there. */
static int span_pin(espix_um_as_t *as, uint32_t uva, uint32_t len, uint32_t need, struct iovec *v, int max)
{
    int n = 0;
    for (uint32_t done = 0; done < len; n++) {
        const uint32_t va = uva + done;
        void *const    k  = (n < max) ? espix_um_user_pin(as, va, need) : NULL;
        if (k == NULL) {
            while (n-- > 0) {
                espix_um_user_unpin(as);
            }
            return 0;
        }
        v[n] = (struct iovec){ .iov_base = k, .iov_len = MIN(len - done, PG - (va & (PG - 1))) };
        done += v[n].iov_len;
    }
    return n;
}

static int32_t sock_send(um_call_t *c, espix_um_sock_t *s, uint32_t uva, uint32_t len, int flags,
                         const struct sockaddr *to, socklen_t tolen)
{
    const bool block = !s->nonblock && !(flags & MSG_DONTWAIT);
    const int kflags = (flags & ~MSG_NOSIGNAL) | MSG_DONTWAIT;
    const int64_t deadline = deadline_of(s->snd_us);

    /* A datagram goes whole, so it is copied in first. */
    if (s->type != SOCK_STREAM || to != NULL) {
        if (len > UM_DGRAM_MAX) {
            return -EMSGSIZE;
        }
        struct iovec v;
        if (!block && span_pin(c->p->as, uva, len, PTE_R, &v, 1) == 1) {
            const int32_t r = sock_ksend(c, s, v.iov_base, len, flags, to, tolen);
            espix_um_user_unpin(c->p->as);
            return r;
        }
        void *buf = malloc(MAX(len, 1u));
        if (buf == NULL) {
            return -ENOMEM;
        }
        int32_t r = espix_um_copyin(c->p->as, buf, uva, len);
        r = (r == 0) ? sock_ksend(c, s, buf, len, flags, to, tolen) : r;
        free(buf);
        return r;
    }

    uint32_t done = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        const void *k = espix_um_user_pin(c->p->as, va, PTE_R);
        if (k == NULL) {
            return done ? (int32_t)done : -EFAULT;
        }
        const uint32_t want = MIN(len - done, PG - (va & (PG - 1)));
        const ssize_t n = lwip_send(s->kfd, k, want, kflags);
        const int err = errno;
        espix_um_user_unpin(c->p->as);
        if (n > 0) {
            done += (uint32_t)n;
            s->connected = true;
            continue;
        }
        if (n < 0 && err == EAGAIN && block) {
            const int32_t r = sock_wait(s->kfd, true, deadline);
            if (r != 0) {
                return done ? (int32_t)done : r;
            }
            continue;
        }
        if (done > 0) {
            break;
        }
        return (n < 0) ? send_failed(c, s, err, flags) : 0;
    }
    return (int32_t)done;
}

/* Nothing to read: on a stream that was never connected there never will be. */
static int32_t recv_none(const espix_um_sock_t *s)
{
    struct sockaddr_storage a;
    socklen_t n = sizeof(a);
    return (s->type == SOCK_STREAM && !s->connected && !s->connecting &&
            lwip_getpeername(s->kfd, (struct sockaddr *)&a, &n) != 0 && errno == ENOTCONN) ? -ENOTCONN : -EAGAIN;
}

/* Into kernel memory, one receive's worth; *from and what the message lost go with it. */
static int32_t sock_krecv(espix_um_sock_t *s, void *buf, uint32_t cap, int flags, struct sockaddr_storage *from,
                          socklen_t *fromlen, int *mflags)
{
    const bool block = !s->nonblock && !(flags & MSG_DONTWAIT);
    const int64_t deadline = deadline_of(s->rcv_us);
    for (;;) {
        struct iovec v = { .iov_base = buf, .iov_len = cap };
        struct msghdr m = { .msg_name = from, .msg_namelen = sizeof(*from), .msg_iov = &v, .msg_iovlen = 1 };
        const ssize_t n = lwip_recvmsg(s->kfd, &m, flags | MSG_DONTWAIT);
        if (n >= 0) {
            *fromlen = m.msg_namelen;
            *mflags  = m.msg_flags;
            return (int32_t)n;
        }
        int32_t r = (errno == EAGAIN) ? recv_none(s) : -errno;
        if (r != -EAGAIN || !block || (r = sock_wait(s->kfd, false, deadline)) != 0) {
            return r;
        }
    }
}

static int32_t sock_recv(um_call_t *c, espix_um_sock_t *s, uint32_t uva, uint32_t len, int flags,
                         uint32_t ufrom, uint32_t ufromlen)
{
    const bool block = !s->nonblock && !(flags & MSG_DONTWAIT);
    const int kflags = flags | MSG_DONTWAIT;
    const int64_t deadline = deadline_of(s->rcv_us);

    /* A datagram that is there goes straight to where it is wanted. */
    if (s->type != SOCK_STREAM) {
        struct iovec            v[3];
        struct sockaddr_storage from;
        const int n = span_pin(c->p->as, uva, MIN(len, UM_DGRAM_MAX), PTE_W, v, 3);
        if (n > 0) {
            struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = v, .msg_iovlen = n };
            const ssize_t got = lwip_recvmsg(s->kfd, &m, kflags);
            const int     err = errno;
            for (int i = 0; i < n; i++) {
                espix_um_user_unpin(c->p->as);
            }
            if (got >= 0) {
                /* lwIP says how long it was, not what fitted. */
                const int32_t r = addr_out(c, ufrom, ufromlen, &from, m.msg_namelen);
                return (r == 0) ? (int32_t)MIN((uint32_t)got, len) : r;
            }
            if (err != EAGAIN || !block) {
                return (err == EAGAIN) ? recv_none(s) : -err;
            }
        }
    }
    /* One to wait for, a peek or a sender's address takes one call, so it comes through a buffer. */
    if (s->type != SOCK_STREAM || (flags & MSG_PEEK) || ufrom != 0) {
        const uint32_t cap = MIN(len, UM_DGRAM_MAX);
        void *buf = malloc(MAX(cap, 1u));
        if (buf == NULL) {
            return -ENOMEM;
        }
        struct sockaddr_storage from;
        socklen_t fromlen = sizeof(from);
        int32_t r;
        for (;;) {
            const ssize_t n = lwip_recvfrom(s->kfd, buf, cap, kflags, (struct sockaddr *)&from, &fromlen);
            if (n >= 0) {
                r = espix_um_copyout(c->p->as, uva, buf, (size_t)n);
                if (r == 0) {
                    r = addr_out(c, ufrom, ufromlen, &from, fromlen);
                }
                if (r == 0) {
                    r = (int32_t)n;
                }
                break;
            }
            r = (errno == EAGAIN) ? recv_none(s) : -errno;
            if (r != -EAGAIN || !block || (r = sock_wait(s->kfd, false, deadline)) != 0) {
                break;
            }
        }
        free(buf);
        return r;
    }

    uint32_t done = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        void *k = espix_um_user_pin(c->p->as, va, PTE_W);
        if (k == NULL) {
            return done ? (int32_t)done : -EFAULT;
        }
        const uint32_t want = MIN(len - done, PG - (va & (PG - 1)));
        const ssize_t n = lwip_recv(s->kfd, k, want, kflags);
        const int err = errno;
        espix_um_user_unpin(c->p->as);
        if (n >= 0) {
            done += (uint32_t)n;
            if ((uint32_t)n < want) {
                break;
            }
            continue;
        }
        if (done > 0) {
            break;
        }
        int32_t r = (err == EAGAIN) ? recv_none(s) : -err;
        if (r != -EAGAIN || !block || (r = sock_wait(s->kfd, false, deadline)) != 0) {
            return r;
        }
    }
    return (int32_t)done;
}

int32_t um_sock_read(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len)
{
    int32_t r;
    espix_um_sock_t *s = chan_get(c, fd, &r);
    if (s != NULL) {
        const struct espix_iovec v = { uva, len };
        r = (s->un != NULL) ? um_unix_recvfrom(c, s, &(um_data_t){ .v = &v, .n = 1 }, len, 0, 0, 0)
                            : sock_recv(c, s, uva, len, 0, 0, 0);
        um_sock_close(s);
    }
    return r;
}

int32_t um_sock_kread(um_call_t *c, uint32_t fd, void *buf, uint32_t len)
{
    int32_t r;
    espix_um_sock_t *s = chan_get(c, fd, &r);
    if (s != NULL) {
        struct sockaddr_storage from;
        socklen_t fromlen;
        int mflags;
        r = (s->un != NULL) ? um_unix_recvfrom(c, s, &(um_data_t){ .k = buf }, len, 0, 0, 0)
                            : sock_krecv(s, buf, len, 0, &from, &fromlen, &mflags);
        um_sock_close(s);
    }
    return r;
}

int32_t um_sock_kwrite(um_call_t *c, uint32_t fd, const void *buf, uint32_t len)
{
    int32_t r;
    espix_um_sock_t *s = chan_get(c, fd, &r);
    if (s != NULL) {
        r = (s->un != NULL) ? um_unix_send(c, s, &(um_data_t){ .k = (void *)(uintptr_t)buf }, len, 0, 0, 0)
                            : sock_ksend(c, s, buf, len, 0, NULL, 0);
        um_sock_close(s);
    }
    return r;
}

int32_t um_sock_write(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len)
{
    int32_t r;
    espix_um_sock_t *s = chan_get(c, fd, &r);
    if (s != NULL) {
        const struct espix_iovec v = { uva, len };
        r = (s->un != NULL) ? um_unix_send(c, s, &(um_data_t){ .v = &v, .n = 1 }, len, 0, 0, 0)
                            : sock_send(c, s, uva, len, 0, NULL, 0);
        um_sock_close(s);
    }
    return r;
}

int32_t um_sock_fcntl(um_call_t *c, uint32_t fd, int cmd, uint32_t arg)
{
    int32_t r;
    espix_um_sock_t *s = chan_get(c, fd, &r);
    if (s == NULL) {
        return r;
    }
    if (cmd == F_SETFL) {
        s->nonblock = (arg & LX_O_NONBLOCK) != 0;
        r = 0;
    } else {
        r = O_RDWR | (s->nonblock ? LX_O_NONBLOCK : 0);
    }
    um_sock_close(s);
    return r;
}

/* ------------------------------------------------------------------ */
/* The calls                                                           */
/* ------------------------------------------------------------------ */

int32_t um_sys_socket(um_call_t *c)
{
    const int type = (int)(c->a[1] & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC));
    if (c->a[0] == LX_AF_UNIX) {
        return um_unix_socket(c);
    }
    if (c->a[0] == LX_AF_NETLINK) {
        return um_netlink_socket(c);
    }
    if (c->a[0] != AF_INET && c->a[0] != AF_INET6) {
        return -EAFNOSUPPORT;
    }
    /* A raw socket sees and forges other programs' packets: root's, as CAP_NET_RAW is. */
    if (type == SOCK_RAW && c->t->slot->info.uid != 0) {
        return -EPERM;
    }
    const int kfd = lwip_socket((int)c->a[0], type, (int)c->a[2]);
    if (kfd < 0) {
        return -errno;
    }
    espix_um_sock_t *s = sock_new(kfd, type);
    if (s == NULL) {
        lwip_close(kfd);
        return -ENOMEM;
    }
    s->nonblock = (c->a[1] & LX_SOCK_NONBLOCK) != 0;
    return um_sock_install(c, s, (c->a[1] & LX_SOCK_CLOEXEC) != 0);
}

int32_t um_sys_bind(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    struct sockaddr_storage a;
    socklen_t alen;
    r = (s->un != NULL) ? um_unix_bind(c, s, c->a[1], c->a[2]) : addr_in(c, c->a[1], c->a[2], &a, &alen);
    if (r == 0 && s->un == NULL) {
        r = um_kret(lwip_bind(s->kfd, (struct sockaddr *)&a, alen));
    }
    um_sock_close(s);
    return r;
}

int32_t um_sys_listen(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s != NULL) {
        /* More would be reset, where Linux lets them wait: this is its somaxconn, which caps without a word too. */
        const int most = MIN(c->a[1], (uint32_t)CONFIG_LWIP_TCP_ACCEPTMBOX_SIZE);
        r = (s->un != NULL) ? espix_unix_listen(s->un, (int)c->a[1]) : um_kret(lwip_listen(s->kfd, most));
        um_sock_close(s);
    }
    return r;
}

static int32_t accept_flags(um_call_t *c, uint32_t flags)
{
    if (flags & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC)) {
        return -EINVAL;
    }
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    if (s->un != NULL) {
        r = um_unix_accept(c, s, c->a[1], c->a[2], flags);
        um_sock_close(s);
        return r;
    }
    const int64_t deadline = deadline_of(s->rcv_us);
    struct sockaddr_storage a;
    socklen_t alen;
    int kfd;
    for (;;) {
        alen = sizeof(a);
        kfd = lwip_accept(s->kfd, (struct sockaddr *)&a, &alen);
        if (kfd >= 0) {
            break;
        }
        r = -errno;
        if (r != -EAGAIN || s->nonblock || (r = sock_wait(s->kfd, false, deadline)) != 0) {
            um_sock_close(s);
            return r;
        }
    }
    um_sock_close(s);

    r = addr_out(c, c->a[1], c->a[2], &a, alen);
    espix_um_sock_t *n = (r == 0) ? sock_new(kfd, SOCK_STREAM) : NULL;
    if (n == NULL) {
        lwip_close(kfd);
        return r ? r : -ENOMEM;
    }
    n->nonblock  = (flags & LX_SOCK_NONBLOCK) != 0;
    n->connected = true;
    return um_sock_install(c, n, (flags & LX_SOCK_CLOEXEC) != 0);
}

int32_t um_sys_accept(um_call_t *c)  { return accept_flags(c, 0); }
int32_t um_sys_accept4(um_call_t *c) { return accept_flags(c, c->a[3]); }

/* lwIP says ECONNRESET of a connection that never was; Linux, that nothing listens there. */
static int connect_error(int err)
{
    return (err == ECONNRESET) ? ECONNREFUSED : err;
}

int32_t um_sys_connect(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    if (s->un != NULL) {
        r = um_unix_connect(c, s, c->a[1], c->a[2]);
        um_sock_close(s);
        return r;
    }
    struct sockaddr_storage a;
    socklen_t alen;
    r = addr_in(c, c->a[1], c->a[2], &a, &alen);
    if (r == 0) {
        r = um_kret(lwip_connect(s->kfd, (struct sockaddr *)&a, alen));
    }
    if (r == -EISCONN && s->connecting) {
        r = 0;
    } else if ((r == -EINPROGRESS || r == -EALREADY) && !s->nonblock) {
        /* Finished by the next connect() if a signal cuts this one short, as Linux's restart does. */
        s->connecting = true;
        r = sock_wait(s->kfd, true, deadline_of(s->snd_us));
        if (r == 0) {
            int err = 0;
            socklen_t len = sizeof(err);
            r = um_kret(lwip_getsockopt(s->kfd, SOL_SOCKET, SO_ERROR, &err, &len));
            if (r == 0 && err != 0) {
                r = -connect_error(err);
            }
        } else if (r == -EAGAIN) {
            r = -EINPROGRESS;
        }
    }
    if (r != -EINTR && r != -EINPROGRESS) {
        s->connecting = false;
    }
    if (r == 0) {
        s->connected = true;
    }
    um_sock_close(s);
    return r;
}

int32_t um_sys_sendto(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    if (s->un != NULL) {
        const struct espix_iovec v = { c->a[1], c->a[2] };
        r = um_unix_send(c, s, &(um_data_t){ .v = &v, .n = 1 }, c->a[2], c->a[3], c->a[4], c->a[5]);
        um_sock_close(s);
        return r;
    }
    struct sockaddr_storage to;
    socklen_t tolen = 0;
    r = (c->a[4] != 0) ? addr_in(c, c->a[4], c->a[5], &to, &tolen) : 0;
    if (r == 0) {
        r = sock_send(c, s, c->a[1], c->a[2], lx_msg_in((int)c->a[3]),
                      c->a[4] ? (struct sockaddr *)&to : NULL, tolen);
    }
    um_sock_close(s);
    return r;
}

int32_t um_sys_recvfrom(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s != NULL) {
        const struct espix_iovec v = { c->a[1], c->a[2] };
        r = (s->un != NULL) ? um_unix_recvfrom(c, s, &(um_data_t){ .v = &v, .n = 1 }, c->a[2], c->a[3], c->a[4], c->a[5])
                            : sock_recv(c, s, c->a[1], c->a[2], lx_msg_in((int)c->a[3]), c->a[4], c->a[5]);
        um_sock_close(s);
    }
    return r;
}

#define MSG_IOV_MAX 64

/* A message's segments, and a kernel buffer for all of them; the bytes, or -errno. */
static int32_t msg_in(um_call_t *c, const struct espix_msghdr *m, struct espix_iovec v[MSG_IOV_MAX], void **buf)
{
    if (m->iovlen > MSG_IOV_MAX) {
        return -EMSGSIZE;
    }
    int32_t r = espix_um_copyin(c->p->as, v, m->iov, m->iovlen * sizeof(v[0]));
    uint32_t total = 0;
    for (uint32_t i = 0; r == 0 && i < m->iovlen; i++) {
        if (v[i].len > UM_DGRAM_MAX - total) {
            v[i].len = UM_DGRAM_MAX - total;
        }
        total += v[i].len;
    }
    if (r != 0) {
        return r;
    }
    *buf = heap_caps_malloc(MAX(total, 1u), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (*buf != NULL) ? (int32_t)total : -ENOMEM;
}

/* The same for a Unix socket, which takes the segments as they are: those, on the heap, and their bytes. */
static int32_t vec_in(um_call_t *c, uint32_t uiov, uint32_t n, struct espix_iovec **v, uint32_t *total)
{
    *v = (n <= UM_IOV_MAX) ? malloc(MAX(n, 1u) * sizeof(**v)) : NULL;
    if (*v == NULL) {
        return (n <= UM_IOV_MAX) ? -ENOMEM : -EMSGSIZE;
    }
    *total = 0;
    const int32_t r = espix_um_copyin(c->p->as, *v, uiov, n * sizeof(**v));
    for (uint32_t i = 0; r == 0 && i < n; i++) {
        (*v)[i].len = MIN((*v)[i].len, INT32_MAX - *total);
        *total += (*v)[i].len;
    }
    return r;
}

static int32_t unix_msg(um_call_t *c, espix_um_sock_t *s, struct espix_msghdr *m, uint32_t flags, bool out)
{
    struct espix_iovec *v;
    uint32_t total;
    int32_t r = vec_in(c, m->iov, m->iovlen, &v, &total);
    if (r == 0) {
        const um_data_t d = { .v = v, .n = m->iovlen };
        r = out ? um_unix_sendmsg(c, s, &d, total, flags, m) : um_unix_recvmsg(c, s, &d, total, flags, m);
    }
    free(v);
    return r;
}

static int32_t send_msg(um_call_t *c, espix_um_sock_t *s, struct espix_msghdr *m, uint32_t flags)
{
    if (s->un != NULL) {
        return unix_msg(c, s, m, flags, true);
    }
    struct espix_iovec v[MSG_IOV_MAX];
    void *buf = NULL;
    const int32_t total = msg_in(c, m, v, &buf);
    int32_t r = total;
    struct sockaddr_storage to;
    socklen_t tolen = 0;
    if (r >= 0) {
        r = (m->name != 0) ? addr_in(c, m->name, m->namelen, &to, &tolen) : 0;
    }
    for (uint32_t i = 0, at = 0; r == 0 && i < m->iovlen; at += v[i++].len) {
        r = espix_um_copyin(c->p->as, (char *)buf + at, v[i].base, v[i].len);
    }
    if (r == 0) {
        r = sock_ksend(c, s, buf, (uint32_t)total, lx_msg_in((int)flags), (m->name != 0) ? (struct sockaddr *)&to : NULL, tolen);
    }
    free(buf);
    return r;
}

/* What came is in m's buffers, and the rest of m as the app is to have it. */
static int32_t recv_msg(um_call_t *c, espix_um_sock_t *s, struct espix_msghdr *m, uint32_t flags)
{
    if (s->un != NULL) {
        return unix_msg(c, s, m, flags, false);
    }
    struct espix_iovec v[MSG_IOV_MAX];
    void *buf = NULL;
    struct sockaddr_storage from = { 0 };
    socklen_t fromlen = 0;
    int mflags = 0;
    int32_t got = msg_in(c, m, v, &buf);
    if (got >= 0) {
        got = sock_krecv(s, buf, (uint32_t)got, lx_msg_in((int)flags), &from, &fromlen, &mflags);
    }
    int32_t r = got;
    for (uint32_t i = 0, at = 0; r >= 0 && i < m->iovlen && at < (uint32_t)got; at += v[i++].len) {
        r = espix_um_copyout(c->p->as, v[i].base, (char *)buf + at, MIN(v[i].len, (uint32_t)got - at));
    }
    free(buf);
    if (r < 0) {
        return r;
    }
    if (m->name != 0) {
        lx_sockaddr_out(&from);
        r = espix_um_copyout(c->p->as, m->name, &from, MIN(m->namelen, fromlen));
        m->namelen = fromlen;
    }
    m->controllen = 0;
    m->flags = (mflags & MSG_TRUNC) ? LX_MSG_TRUNC : 0;
    return (r < 0) ? r : got;
}

int32_t um_sys_sendmsg(um_call_t *c)
{
    struct espix_msghdr m;
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s != NULL) {
        r = espix_um_copyin(c->p->as, &m, c->a[1], sizeof(m));
        r = (r == 0) ? send_msg(c, s, &m, c->a[2]) : r;
        um_sock_close(s);
    }
    return r;
}

int32_t um_sys_recvmsg(um_call_t *c)
{
    struct espix_msghdr m;
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s != NULL) {
        r = espix_um_copyin(c->p->as, &m, c->a[1], sizeof(m));
        r = (r == 0) ? recv_msg(c, s, &m, c->a[2]) : r;
        um_sock_close(s);
    }
    const int32_t out = (r >= 0) ? espix_um_copyout(c->p->as, c->a[1], &m, sizeof(m)) : 0;
    return (out < 0) ? out : r;
}

int32_t um_sock_vec(um_call_t *c, uint32_t fd, uint32_t uiov, uint32_t n, bool out)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, fd, &r);
    if (s != NULL) {
        struct espix_msghdr m = { .iov = uiov, .iovlen = n };
        r = (s->un == NULL && s->type == SOCK_STREAM) ? -ENOTSOCK : out ? send_msg(c, s, &m, 0) : recv_msg(c, s, &m, 0);
        um_sock_close(s);
    }
    return r;
}

int32_t um_sys_shutdown(um_call_t *c)
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s != NULL) {
        r = (s->un != NULL) ? espix_unix_shutdown(s->un, (int)c->a[1]) : um_kret(lwip_shutdown(s->kfd, (int)c->a[1]));
        um_sock_close(s);
    }
    return r;
}

static bool is_timeo(int level, int name)
{
    return level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO);
}

/* A timeout's value: two 64-bit words, of which a 32-bit libc sets half the second. */
typedef struct {
    int64_t sec;
    int32_t usec, pad;
} timeo_t;

int32_t um_sys_setsockopt(um_call_t *c)
{
    int level = (int)c->a[1], name = (int)c->a[2];
    uint32_t len = c->a[4];
    if (len > UM_OPT_MAX) {
        return -EINVAL;
    }
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    uint32_t v[UM_OPT_MAX / 4] = { 0 };
    const int ulevel = level, uname = name;
    const bool lw = lx_sockopt(&level, &name);
    if (s->un != NULL && !(lw && is_timeo(level, name))) {
        r = (len < sizeof(int32_t)) ? -EINVAL : espix_um_copyin(c->p->as, v, c->a[3], sizeof(int32_t));
        r = (r == 0) ? um_unix_setopt(s, ulevel, uname, (int32_t)v[0]) : r;
        um_sock_close(s);
        return r;
    }
    r = lw ? espix_um_copyin(c->p->as, v, c->a[3], len) : -ENOPROTOOPT;
    if (r == 0 && is_timeo(level, name)) {
        /* The timeouts are ours to keep: lwIP's never block. */
        timeo_t tv;
        memcpy(&tv, v, sizeof(tv));
        if (len < sizeof(tv)) {
            r = -EINVAL;
        } else if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) {
            r = -EDOM;
        } else {
            *((name == SO_RCVTIMEO) ? &s->rcv_us : &s->snd_us) = tv.sec * 1000000 + tv.usec;
        }
    } else if (r == 0) {
        /* A name, which lwIP takes in a struct ifreq. */
        if (level == SOL_SOCKET && name == SO_BINDTODEVICE) {
            ((char *)v)[IFNAMSIZ - 1] = '\0';
            len = sizeof(struct ifreq);
        }
        r = um_kret(lwip_setsockopt(s->kfd, level, name, v, len));
    }
    um_sock_close(s);
    return r;
}

int32_t um_sys_getsockopt(um_call_t *c)
{
    int level = (int)c->a[1], name = (int)c->a[2];
    socklen_t ulen;
    int32_t r = espix_um_copyin(c->p->as, &ulen, c->a[4], sizeof(ulen));
    if (r != 0) {
        return r;
    }
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    uint32_t v[UM_OPT_MAX / 4] = { 0 };
    socklen_t len = MIN(ulen, (socklen_t)UM_OPT_MAX);
    const int ulevel = level, uname = name;
    const bool lw = lx_sockopt(&level, &name);
    if (s->un != NULL && !(lw && is_timeo(level, name))) {
        r = um_unix_getopt(s, ulevel, uname, v, &len);
    } else if (!lw) {
        r = -ENOPROTOOPT;
    } else if (is_timeo(level, name)) {
        r = 0;
        const int64_t us = (name == SO_RCVTIMEO) ? s->rcv_us : s->snd_us;
        const timeo_t tv = { .sec = us / 1000000, .usec = (int32_t)(us % 1000000) };
        len = MIN(len, (socklen_t)sizeof(tv));
        memcpy(v, &tv, len);
    } else {
        r = um_kret(lwip_getsockopt(s->kfd, level, name, v, &len));
        if (r == 0 && level == SOL_SOCKET && name == SO_ERROR) {
            v[0] = (uint32_t)lx_errno(s->connected ? (int)v[0] : connect_error((int)v[0]));
        }
    }
    um_sock_close(s);
    if (r == 0) {
        r = espix_um_copyout(c->p->as, c->a[3], v, len);
    }
    return (r == 0) ? espix_um_copyout(c->p->as, c->a[4], &len, sizeof(len)) : r;
}

/* getsockname() and getpeername(). */
static int32_t sock_name(um_call_t *c, int (*fn)(int, struct sockaddr *, socklen_t *))
{
    int32_t r;
    espix_um_sock_t *s = sock_get(c, c->a[0], &r);
    if (s == NULL) {
        return r;
    }
    if (s->un != NULL) {
        r = um_unix_name(c, s, fn == lwip_getpeername, c->a[1], c->a[2]);
        um_sock_close(s);
        return r;
    }
    struct sockaddr_storage a;
    socklen_t alen = sizeof(a);
    r = um_kret(fn(s->kfd, (struct sockaddr *)&a, &alen));
    um_sock_close(s);
    return (r == 0) ? addr_out(c, c->a[1], c->a[2], &a, alen) : r;
}

int32_t um_sys_getsockname(um_call_t *c) { return sock_name(c, lwip_getsockname); }
int32_t um_sys_getpeername(um_call_t *c) { return sock_name(c, lwip_getpeername); }

/* A terminal's requests on fds 0-2, answered by the session's tty; a pipe (an exec's stdin) is not a terminal. */
static int32_t tty_ioctl(um_call_t *c, espix_tty_t *t, uint32_t req, uint32_t arg)
{
    espix_um_as_t *const as = c->p->as;
    if (req == ESPIX_FIONREAD) {
        const int n = (int)espix_tty_readable(t);
        return espix_um_copyout(as, arg, &n, sizeof(n));
    }
    if (espix_tty_is_pipe(t)) {
        return -ENOTTY;
    }
    struct termios tio;
    struct espix_termios u;
    struct winsize ws;
    int32_t r;
    switch (req) {
    case ESPIX_TCGETS:
        espix_tty_getattr(t, &tio);
        lx_termios_out(&tio, &u);
        return espix_um_copyout(as, arg, &u, sizeof(u));
    case ESPIX_TCSETS:
    case ESPIX_TCSETS + 1:
    case ESPIX_TCSETS + 2:
        r = espix_um_copyin(as, &u, arg, sizeof(u));
        if (r == 0) {
            lx_termios_in(&u, &tio);
            espix_tty_setattr(t, (int)(req - ESPIX_TCSETS), &tio);
        }
        return r;
    case ESPIX_TCSBRK:
    case ESPIX_TCXONC:
        return 0;
    case ESPIX_TCFLSH:
        espix_tty_getattr(t, &tio);
        espix_tty_setattr(t, TCSAFLUSH, &tio);
        return 0;
    case ESPIX_TIOCGWINSZ: {
        int cols, rows;
        espix_tty_get_winsize(t, &cols, &rows);
        ws = (struct winsize){ .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
        return espix_um_copyout(as, arg, &ws, sizeof(ws));
    }
    case ESPIX_TIOCSWINSZ:
        r = espix_um_copyin(as, &ws, arg, sizeof(ws));
        if (r == 0) {
            espix_tty_set_winsize(t, ws.ws_col, ws.ws_row);
        }
        return r;
    case ESPIX_TIOCGPGRP: {
        const int pg = (int)espix_tty_get_fg(t);
        return espix_um_copyout(as, arg, &pg, sizeof(pg));
    }
    case ESPIX_TIOCSPGRP: {
        int pg;
        r = espix_um_copyin(as, &pg, arg, sizeof(pg));
        if (r == 0) {
            espix_tty_set_fg(t, (pid_t)pg);
        }
        return r;
    }
    default:
        return -ENOTTY;
    }
}

#define IF_INDEX_MAX 32         /* lwIP numbers interfaces from 1, as they are made */

/* SIOCGIFCONF: every interface with an IPv4 address. */
static int32_t if_conf(um_call_t *c, uint32_t uva)
{
    struct espix_ifconf conf;
    int32_t r = espix_um_copyin(c->p->as, &conf, uva, sizeof(conf));
    if (r != 0) {
        return r;
    }
    const uint32_t room = (conf.req == 0) ? UINT32_MAX : (uint32_t)MAX(conf.len, 0) / sizeof(struct espix_ifreq);
    uint32_t       k    = 0;
    for (int32_t index = 1; index <= IF_INDEX_MAX && k < room && r == 0; index++) {
        struct espix_ifreq q = { 0 };
        memcpy(q.data, &index, sizeof(index));
        if (espix_proc_ifreq(ESPIX_SIOCGIFNAME, &q) == 0 && espix_proc_ifreq(ESPIX_SIOCGIFADDR, &q) == 0) {
            r = (conf.req == 0) ? 0 : espix_um_copyout(c->p->as, conf.req + k * sizeof(q), &q, sizeof(q));
            k++;
        }
    }
    conf.len = (int32_t)(k * sizeof(struct espix_ifreq));
    return (r == 0) ? espix_um_copyout(c->p->as, uva, &conf, sizeof(conf)) : r;
}

/* A request about an interface: those that ask are answered, and root's that set go to one that takes them. */
static int32_t if_ioctl(um_call_t *c, uint32_t req, uint32_t uva)
{
    struct espix_ifreq q;
    if (req == ESPIX_SIOCGIFCONF) {
        return if_conf(c, uva);
    }
    if (espix_ifreq_sets(req) && c->t->slot->info.uid != 0) {
        return -EPERM;
    }
    int32_t r = espix_um_copyin(c->p->as, &q, uva, sizeof(q));
    r = (r == 0) ? espix_proc_ifreq(req, &q) : r;
    return (r == 0) ? espix_um_copyout(c->p->as, uva, &q, sizeof(q)) : r;
}

int32_t um_sys_ioctl(um_call_t *c)
{
    const uint32_t req = c->a[1];
    int32_t r;
    const espix_um_fd_t *std = um_fd_get(c->p, c->a[0]);
    if (std != NULL && std->kind == ESPIX_UM_FD_STD) {
        espix_tty_t *const t = um_fd_tty(c->t->slot, std);
        return (t != NULL) ? tty_ioctl(c, t, req, c->a[2]) : -ENOTTY;
    }
    int v = 0;
    if (std != NULL && std->kind == ESPIX_UM_FD_FILE && espix_pipe_is(std->kfd)) {
        if (req == ESPIX_FIONBIO) {
            r = espix_um_copyin(c->p->as, &v, c->a[2], sizeof(v));
            return (r == 0) ? um_kret(ioctl(std->kfd, FIONBIO, &v)) : r;
        }
        r = (req == ESPIX_FIONREAD) ? um_kret(ioctl(std->kfd, FIONREAD, &v)) : -ENOTTY;
        return (r == 0) ? espix_um_copyout(c->p->as, c->a[2], &v, sizeof(v)) : r;
    }
    espix_um_sock_t *s = chan_get(c, c->a[0], &r);
    if (s == NULL) {
        return (r == -ENOTSOCK) ? -ENOTTY : r;
    }
    if (req == ESPIX_FIONBIO) {
        r = espix_um_copyin(c->p->as, &v, c->a[2], sizeof(v));
        if (r == 0) {
            s->nonblock = v != 0;
        }
    } else if (s->is_tun) {
        r = um_tun_ioctl(c, s, req, c->a[2]);
    } else if (req == ESPIX_FIONREAD) {
        r = (s->un != NULL) ? (v = espix_unix_unread(s->un)) : um_kret(lwip_ioctl(s->kfd, FIONREAD, &v));
        r = MIN(r, 0);
        if (r == 0) {
            r = espix_um_copyout(c->p->as, c->a[2], &v, sizeof(v));
        }
    } else if (req >= ESPIX_SIOCGIFNAME && req <= ESPIX_SIOCGIFMAP) {
        r = if_ioctl(c, req, c->a[2]);
    } else {
        r = -ENOTTY;
    }
    um_sock_close(s);
    return r;
}

/* ------------------------------------------------------------------ */
/* poll                                                                */
/* ------------------------------------------------------------------ */

#define POLL_ANY (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM)

/* The sockets as they are now; true when that is the answer: one of them is ready, or `enough`, no waiting asked for. */
static bool poll_look(struct pollfd *k, espix_um_sock_t *const *held, uint32_t nfds, um_unix_poll_t *un, bool enough)
{
    struct pollfd s[nfds ? nfds : 1];
    for (uint32_t i = 0; i < nfds; i++) {
        s[i] = (struct pollfd){ .fd = (held[i] != NULL) ? k[i].fd : -1, .events = k[i].events };
    }
    enough |= lwip_poll(s, nfds, 0) > 0;
    enough |= un->n > 0 && espix_unix_poll_look(un->p, un->n);
    for (uint32_t i = 0; enough && i < nfds; i++) {
        k[i].revents = s[i].revents;
    }
    return enough;
}

/*
 * Sockets, devices and stdin's tty wait in espix_abi_poll(); a regular file or directory is always
 * ready, as POSIX has it, and so is stdout. stdin with no tty behind it (a redirect) is ready too.
 */
static int32_t poll_set(um_call_t *c, struct pollfd *u, uint32_t nfds, int ms)
{
    struct pollfd k[nfds + 1];
    espix_um_sock_t *held[nfds ? nfds : 1];
    int files[nfds ? nfds : 1];
    short asked[nfds ? nfds : 1];
    um_unix_poll_t un = { 0 };

    xSemaphoreTake(c->p->lock, portMAX_DELAY);
    for (uint32_t i = 0; i < nfds; i++) {
        asked[i] = u[i].events;
        u[i].events = lx_poll_in(u[i].events);
        u[i].revents = 0;
        k[i] = (struct pollfd){ .fd = -1, .events = u[i].events };
        held[i] = NULL;
        files[i] = -1;
        if (u[i].fd < 0) {
            continue;
        }
        const espix_um_fd_t *e = um_fd_get(c->p, (uint32_t)u[i].fd);
        if (e == NULL) {
            u[i].revents = POLLNVAL;
        } else if (e->kind == ESPIX_UM_FD_SOCK) {
            held[i] = e->sock;
            __atomic_add_fetch(&e->sock->refs, 1, __ATOMIC_RELAXED);
            k[i].fd = e->sock->kfd;
            un.n += e->sock->un != NULL;
        } else if (e->kind == ESPIX_UM_FD_FILE) {
            files[i] = e->kfd;
        } else if (e->kind == ESPIX_UM_FD_STD && e->std != 0 && e->std != ESPIX_UM_TTY) {
            u[i].revents = u[i].events & (POLLOUT | POLLWRNORM);
        } else if (e->kind == ESPIX_UM_FD_STD && um_fd_tty(c->t->slot, e) != NULL &&
                   espix_tty_fileno(um_fd_tty(c->t->slot, e)) >= 0) {
            k[i].fd = espix_tty_fileno(um_fd_tty(c->t->slot, e));
        } else {
            u[i].revents = u[i].events & POLL_ANY;
        }
    }
    xSemaphoreGive(c->p->lock);

    int  ready = 0;
    bool ask   = false;         /* whether select() has anything to say that is not known here */
    bool plain = true;          /* whether all of it can be looked at without select(): no device, no terminal */
    bool piped = false, lwip = false;
    for (uint32_t i = 0; i < nfds; i++) {
        struct stat st;
        if (files[i] >= 0) {
            if (espix_pipe_is(files[i])) {
                k[i].fd = files[i];
                piped   = true;
                ready += (espix_pipe_events(files[i]) & (u[i].events | POLLERR | POLLHUP)) != 0;
            } else if (fstat(files[i], &st) != 0) {
                u[i].revents = POLLNVAL;
            } else if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
                u[i].revents = u[i].events & POLL_ANY;
            } else {
                k[i].fd = files[i];
                ask     = true;
                plain   = false;
            }
        } else {
            ask   |= k[i].fd >= 0;
            plain &= k[i].fd < 0 || held[i] != NULL;
            lwip  |= k[i].fd >= 0 && held[i] != NULL;
        }
        ready += u[i].revents != 0;
    }

    int32_t r = 0;
    if (un.n > 0) {
        un.p = heap_caps_calloc((size_t)un.n, sizeof(*un.p), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        for (uint32_t i = 0, at = 0; un.p != NULL && i < nfds; i++) {
            if (held[i] != NULL && held[i]->un != NULL) {
                un.p[at++] = (espix_unix_poll_t){ .u = held[i]->un, .events = asked[i] };
            }
        }
        r = (un.p != NULL) ? 0 : -ENOMEM;
    }
    if (r != 0 || (plain && poll_look(k, held, nfds, &un, ready > 0 || ms == 0))) {
        /* Known without a wait. */
    } else if (plain && lwip && !piped) {
        r = sockets_poll(k, nfds, &un, (ms >= 0) ? esp_timer_get_time() + (int64_t)ms * 1000 : -1);
    } else if (un.n > 0) {
        r = um_unix_poll(&un, k, nfds, ready ? 0 : ms);
    } else if (ask || ready == 0) {
        static const espix_poll_also_t none;
        r = (espix_abi_poll_also(k, nfds, ready ? 0 : ms, &none) < 0) ? -errno : 0;
    }
    short got[nfds ? nfds : 1];
    for (uint32_t i = 0, at = 0; i < nfds; i++) {
        got[i] = (un.p != NULL && held[i] != NULL && held[i]->un != NULL) ? un.p[at++].revents : 0;
    }
    free(un.p);
    for (uint32_t i = 0; i < nfds; i++) {
        if (held[i] != NULL) {
            um_sock_close(held[i]);
        }
    }
    if (r != 0) {
        return r;
    }

    ready = 0;
    for (uint32_t i = 0; i < nfds; i++) {
        if (k[i].fd >= 0) {
            u[i].revents = (files[i] >= 0 && espix_pipe_is(files[i])) ? espix_pipe_events(files[i]) : k[i].revents;
        }
        u[i].revents = got[i] | (lx_poll_out(u[i].revents) & (asked[i] | LX_POLL_ERRS));
        ready += u[i].revents != 0;
    }
    return ready;
}

static int32_t poll_fds(um_call_t *c, int ms)
{
    const uint32_t nfds = c->a[1];
    if (nfds > UM_POLL_MAX) {
        return -EINVAL;
    }
    struct pollfd u[nfds ? nfds : 1];
    int32_t r = espix_um_copyin(c->p->as, u, c->a[0], nfds * sizeof(u[0]));
    const int32_t ready = (r == 0) ? poll_set(c, u, nfds, ms) : r;
    /* Only revents is the call's to write. */
    for (uint32_t i = 0; r == 0 && ready >= 0 && i < nfds; i++) {
        r = espix_um_copyout(c->p->as, c->a[0] + i * sizeof(u[0]) + offsetof(struct pollfd, revents),
                             &u[i].revents, sizeof(u[i].revents));
    }
    return (r == 0) ? ready : r;
}

/* What a set of select()'s asks of poll, and which of poll's answers put a descriptor in it. */
static const struct {
    short ask, got;
} s_select[3] = {
    { LX_POLLIN, LX_POLLIN | LX_POLLHUP | LX_POLLERR }, { LX_POLLOUT, LX_POLLOUT | LX_POLLERR }, { LX_POLLPRI, LX_POLLPRI },
};

static int32_t select_fds(um_call_t *c, int ms)
{
    const uint32_t words = MIN((c->a[0] + 31) / 32, (uint32_t)(ESPIX_UM_FDS + 31) / 32);
    uint32_t set[3][(ESPIX_UM_FDS + 31) / 32] = { 0 };
    struct pollfd u[UM_POLL_MAX];
    int32_t r = ((int32_t)c->a[0] < 0) ? -EINVAL : 0;
    for (int s = 0; r == 0 && s < 3; s++) {
        r = (c->a[1 + s] != 0) ? espix_um_copyin(c->p->as, set[s], c->a[1 + s], words * 4) : 0;
    }
    uint32_t n = 0;
    for (uint32_t fd = 0; r == 0 && fd < MIN(c->a[0], words * 32); fd++) {
        short ask = 0;
        for (int s = 0; s < 3; s++) {
            ask |= (set[s][fd / 32] >> (fd % 32) & 1) ? s_select[s].ask : 0;
        }
        if (ask != 0 && n == UM_POLL_MAX) {
            r = -EINVAL;
        } else if (ask != 0) {
            u[n++] = (struct pollfd){ .fd = (int)fd, .events = ask };
        }
    }
    r = (r == 0) ? poll_set(c, u, n, ms) : r;
    if (r < 0) {
        return r;
    }
    int32_t ready = 0;
    uint32_t out[3][(ESPIX_UM_FDS + 31) / 32] = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        if (u[i].revents & LX_POLLNVAL) {
            return -EBADF;
        }
        for (int s = 0; s < 3; s++) {
            const uint32_t bit = 1u << (u[i].fd % 32);
            if ((set[s][u[i].fd / 32] & bit) && (u[i].revents & s_select[s].got)) {
                out[s][u[i].fd / 32] |= bit;
                ready++;
            }
        }
    }
    r = 0;
    for (int s = 0; r == 0 && s < 3; s++) {
        r = (c->a[1 + s] != 0) ? espix_um_copyout(c->p->as, c->a[1 + s], out[s], words * 4) : 0;
    }
    return (r == 0) ? ready : r;
}


/* A timeout in ms from a timespec at uva, -1 for none at all. */
int32_t um_timeout_in(um_call_t *c, uint32_t uva, int *ms)
{
    *ms = -1;
    if (uva == 0) {
        return 0;
    }
    struct espix_timespec ts;
    const int32_t r = espix_um_copyin(c->p->as, &ts, uva, sizeof(ts));
    if (r != 0) {
        return r;
    }
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) {
        return -EINVAL;
    }
    *ms = (ts.sec >= INT32_MAX / 1000) ? INT32_MAX : (int)(ts.sec * 1000 + (ts.nsec + 999999) / 1000000);
    return 0;
}

/* wait with the caller's signal mask swapped for it, as sigsuspend swaps it, so no signal slips in between. */
static int32_t wait_masked(um_call_t *c, uint32_t uset, uint32_t len, int ms, int32_t (*wait)(um_call_t *c, int ms))
{
    if (uset == 0) {
        return wait(c, ms);
    }
    uint64_t set;
    const int32_t r = (len != sizeof(set)) ? -EINVAL : espix_um_copyin(c->p->as, &set, uset, sizeof(set));
    if (r != 0) {
        return r;
    }
    const espix_sigmask_t mask = set & ~ESPIX_SIG_UNCATCHABLE;
    if (um_nommu(c)) {
        /* Without an MMU a handler runs here, under this mask, so the caller's goes straight back. */
        espix_proc_slot_t *const s = c->t->slot;
        const espix_sigmask_t saved = s->sig_blocked;
        s->sig_blocked = mask;
        const int32_t n = wait(c, ms);
        if (n == -EINTR) {
            (void)espix_sigcheck_mask();
        }
        s->sig_blocked = saved;
        return n;
    }
    /* A handler runs on the way out, under this mask; delivery puts the caller's back, as after sigsuspend. */
    c->t->sig_saved   = c->t->sig_blocked;
    c->t->suspended   = true;
    c->t->sig_blocked = mask;
    const int32_t n = wait(c, ms);
    if (n != -EINTR) {
        c->t->sig_blocked = c->t->sig_saved;
        c->t->suspended   = false;
    }
    return n;
}

int32_t um_sys_ppoll(um_call_t *c)
{
    int ms;
    const int32_t r = um_timeout_in(c, c->a[2], &ms);
    return (r != 0) ? r : wait_masked(c, c->a[3], c->a[4], ms, poll_fds);
}

int32_t um_sys_pselect6(um_call_t *c)
{
    int ms;
    uint32_t mask[2] = { 0 };
    int32_t r = um_timeout_in(c, c->a[4], &ms);
    if (r == 0 && c->a[5] != 0) {
        r = espix_um_copyin(c->p->as, mask, c->a[5], sizeof(mask));
    }
    return (r != 0) ? r : wait_masked(c, mask[0], mask[1], ms, select_fds);
}

/* ------------------------------------------------------------------ */
/* Names and entropy                                                   */
/* ------------------------------------------------------------------ */

int32_t um_sys_getaddrinfo(um_call_t *c)
{
    char node[256], serv[32];
    int32_t r;
    if (c->a[0] != 0 && (r = espix_um_strin(c->p->as, node, c->a[0], sizeof(node))) < 0) {
        return r;
    }
    if (c->a[1] != 0 && (r = espix_um_strin(c->p->as, serv, c->a[1], sizeof(serv))) < 0) {
        return r;
    }
    struct addrinfo hints = { 0 };
    if (c->a[2] != 0) {
        struct espix_addrinfo h;
        if ((r = espix_um_copyin(c->p->as, &h, c->a[2], sizeof(h))) != 0) {
            return r;
        }
        hints = (struct addrinfo){ .ai_flags = lx_ai_flags_in(h.flags), .ai_family = h.family,
                                   .ai_socktype = h.socktype, .ai_protocol = h.protocol };
    }
    struct addrinfo *res = NULL;
    const int eai = lwip_getaddrinfo(c->a[0] ? node : NULL, c->a[1] ? serv : NULL,
                                     c->a[2] ? &hints : NULL, &res);
    if (eai != 0) {
        return lx_eai(eai);
    }
    int32_t n = 0;
    for (const struct addrinfo *ai = res; ai != NULL && (uint32_t)n < c->a[4]; ai = ai->ai_next, n++) {
        struct espix_addrinfo o = { .family = ai->ai_family,
                                    .socktype = ai->ai_socktype, .protocol = ai->ai_protocol,
                                    .addrlen = MIN(ai->ai_addrlen, sizeof(o.addr)) };
        memcpy(o.addr, ai->ai_addr, o.addrlen);
        lx_sockaddr_out(o.addr);
        if ((r = espix_um_copyout(c->p->as, c->a[3] + n * sizeof(o), &o, sizeof(o))) != 0) {
            n = r;
            break;
        }
    }
    lwip_freeaddrinfo(res);
    return n;
}

int32_t um_sys_getrandom(um_call_t *c)
{
    const uint32_t uva = c->a[0], len = c->a[1];
    uint32_t done = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        void *k = espix_um_user_pin(c->p->as, va, PTE_W);
        if (k == NULL) {
            return done ? (int32_t)done : -EFAULT;
        }
        const uint32_t want = MIN(len - done, PG - (va & (PG - 1)));
        esp_fill_random(k, want);
        espix_um_user_unpin(c->p->as);
        done += want;
    }
    return (int32_t)done;
}
