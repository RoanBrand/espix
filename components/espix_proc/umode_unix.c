/*
 * Unix sockets as syscalls: the sockets of unix.c behind the process's descriptors, their names, and the
 * app's memory. umode_net.c's calls come here for a socket that has one.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_unix.h"
#include "linux_abi.h"
#include "umode_sys.h"

#define PIECE    (16u * 1024u)      /* the most of a stream's write queued as one */
#define NAME_AT  2u                 /* sun_path, past the family */
#define BUF_SIZE 65536              /* what SO_SNDBUF and SO_RCVBUF say */

typedef struct {
    um_call_t       *c;
    const um_data_t *d;
} place_t;

int32_t um_data_copy(um_call_t *c, const um_data_t *d, uint32_t at, void *k, uint32_t n, bool in)
{
    if (d->k != NULL) {
        in ? memcpy(k, (const char *)d->k + at, n) : memcpy((char *)d->k + at, k, n);
        return 0;
    }
    int32_t r = 0;
    for (uint32_t i = 0; r == 0 && n > 0 && i < d->n; i++) {
        if (at >= d->v[i].len) {
            at -= d->v[i].len;
            continue;
        }
        const uint32_t part = MIN(n, d->v[i].len - at);
        r  = in ? espix_um_copyin(c->p->as, k, d->v[i].base + at, part) : espix_um_copyout(c->p->as, d->v[i].base + at, k, part);
        k  = (char *)k + part;
        n -= part;
        at = 0;
    }
    return r;
}

static int64_t until(int64_t us)
{
    return (us > 0) ? esp_timer_get_time() + us : -1;
}

/* ------------------------------------------------------------------ */
/* Names                                                               */
/* ------------------------------------------------------------------ */

/* The app's sockaddr_un: 0 with its bytes, len 0 for no name at all, which asks bind() to choose one. */
static int32_t name_in(um_call_t *c, uint32_t uaddr, uint32_t len, espix_unix_name_t *n, char path[ESPIX_UNIX_PATH + 1])
{
    uint8_t a[NAME_AT + ESPIX_UNIX_PATH] = { 0 };
    uint16_t family;
    if (len < NAME_AT || len > sizeof(a)) {
        return -EINVAL;
    }
    const int32_t r = espix_um_copyin(c->p->as, a, uaddr, len);
    memcpy(&family, a, sizeof(family));
    if (r != 0 || family != LX_AF_UNIX) {
        return (r != 0) ? r : -EINVAL;
    }
    *n = (espix_unix_name_t){ .len = len - NAME_AT };
    memcpy(n->text, a + NAME_AT, n->len);
    memcpy(path, n->text, n->len);
    path[n->len] = '\0';
    if (path[0] != '\0') {
        n->len = strlen(path);
    }
    return 0;
}

static bool is_path(const espix_unix_name_t *n)
{
    return n->len > 0 && n->text[0] != '\0';
}

/* Someone else's name, to send or connect to. */
static int32_t name_of(um_call_t *c, uint32_t uaddr, uint32_t len, espix_unix_name_t *n)
{
    char path[ESPIX_UNIX_PATH + 1];
    const int32_t r = name_in(c, uaddr, len, n, path);
    if (r != 0 || n->len == 0) {
        return (r != 0) ? r : -EINVAL;
    }
    return is_path(n) ? um_kret(espix_fs_sock(path, &n->id)) : 0;
}

/* A name out to the app, as addr_out() has an lwIP address: what fits, and the whole length in *len. */
static int32_t name_out(um_call_t *c, uint32_t uaddr, uint32_t have, const espix_unix_name_t *n, uint32_t *len)
{
    uint8_t a[NAME_AT + ESPIX_UNIX_PATH + 1] = { LX_AF_UNIX, 0 };
    memcpy(a + NAME_AT, n->text, n->len);
    *len = NAME_AT + n->len + (is_path(n) ? 1 : 0);
    return espix_um_copyout(c->p->as, uaddr, a, MIN(have, *len));
}

static int32_t name_reply(um_call_t *c, uint32_t uaddr, uint32_t ulen, const espix_unix_name_t *n)
{
    if (uaddr == 0 || ulen == 0) {
        return 0;
    }
    uint32_t have, len;
    int32_t r = espix_um_copyin(c->p->as, &have, ulen, sizeof(have));
    r = (r == 0 && (int32_t)have < 0) ? -EINVAL : r;
    r = (r == 0) ? name_out(c, uaddr, have, n, &len) : r;
    return (r == 0) ? espix_um_copyout(c->p->as, ulen, &len, sizeof(len)) : r;
}

/* ------------------------------------------------------------------ */
/* The calls                                                           */
/* ------------------------------------------------------------------ */

static espix_um_sock_t *wrap(espix_unix_t *un, bool nonblock)
{
    espix_um_sock_t *const s = calloc(1, sizeof(*s));
    if (s == NULL) {
        espix_unix_close(un);
        return NULL;
    }
    *s = (espix_um_sock_t){ .kfd = -1, .un = un, .refs = 1, .type = espix_unix_type(un), .nonblock = nonblock };
    return s;
}

/* socket()'s type and protocol, or -errno. */
static int unix_type(uint32_t type, uint32_t protocol)
{
    type &= ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC);
    if (protocol != 0 && protocol != LX_AF_UNIX) {
        return -EPROTONOSUPPORT;
    }
    return (type == SOCK_STREAM || type == SOCK_DGRAM || type == LX_SOCK_SEQPACKET) ? (int)type
         : (type == SOCK_RAW) ? SOCK_DGRAM : -ESOCKTNOSUPPORT;
}

int32_t um_unix_socket(um_call_t *c)
{
    const int type = unix_type(c->a[1], c->a[2]);
    if (type < 0) {
        return type;
    }
    espix_unix_t *const un = espix_unix_new(type);
    espix_um_sock_t *const s = (un != NULL) ? wrap(un, (c->a[1] & LX_SOCK_NONBLOCK) != 0) : NULL;
    return (s != NULL) ? um_sock_install(c, s, (c->a[1] & LX_SOCK_CLOEXEC) != 0) : -ENOMEM;
}

int32_t um_sys_socketpair(um_call_t *c)
{
    if (c->a[0] != LX_AF_UNIX) {
        return (c->a[0] == AF_INET || c->a[0] == AF_INET6) ? -EOPNOTSUPP : -EAFNOSUPPORT;
    }
    const int type = unix_type(c->a[1], c->a[2]);
    espix_unix_t *un[2];
    int32_t r = (type < 0) ? type : espix_unix_pair(type, un);
    if (r != 0) {
        return r;
    }
    int32_t fds[2] = { -1, -1 };
    for (int i = 0; i < 2; i++) {
        espix_um_sock_t *const s = wrap(un[i], (c->a[1] & LX_SOCK_NONBLOCK) != 0);
        fds[i] = (s == NULL) ? -ENOMEM : um_sock_install(c, s, (c->a[1] & LX_SOCK_CLOEXEC) != 0);
        r = (fds[i] < 0) ? fds[i] : r;
    }
    r = (r == 0) ? espix_um_copyout(c->p->as, c->a[3], fds, sizeof(fds)) : r;
    for (int i = 0; r != 0 && i < 2; i++) {
        if (fds[i] >= 0) {
            (void)um_fd_close(c->p, (uint32_t)fds[i]);
        }
    }
    return r;
}

/* A name nobody has, for a bind() that gives none: five hex digits, abstract, as Linux chooses it. */
static int32_t bind_any(espix_um_sock_t *s)
{
    static uint32_t s_next;
    int32_t r = -EADDRINUSE;
    for (int i = 0; i < 1000 && r == -EADDRINUSE; i++) {
        espix_unix_name_t n = { .len = 6 };
        snprintf(n.text + 1, sizeof(n.text) - 1, "%05x", (unsigned)(__atomic_add_fetch(&s_next, 1, __ATOMIC_RELAXED) & 0xfffff));
        r = espix_unix_bind_begin(s->un);
        r = (r == 0) ? espix_unix_bind_end(s->un, &n) : r;
    }
    return r;
}

int32_t um_unix_bind(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t len)
{
    espix_unix_name_t n;
    char path[ESPIX_UNIX_PATH + 1];
    int32_t r = name_in(c, uaddr, len, &n, path);
    if (r != 0 || n.len == 0) {
        return (r != 0) ? r : bind_any(s);
    }
    r = espix_unix_bind_begin(s->un);
    if (r != 0) {
        return r;
    }
    if (is_path(&n)) {
        r = um_kret(espix_fs_mksock(path, 0777 & ~espix_proc_umask(), &n.id));
        r = (r == -EEXIST) ? -EADDRINUSE : r;
    }
    const int32_t end = espix_unix_bind_end(s->un, (r == 0) ? &n : NULL);
    if (r == 0 && end != 0 && is_path(&n)) {
        (void)unlink(path);
    }
    return (r != 0) ? r : end;
}

int32_t um_unix_connect(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t len)
{
    espix_unix_name_t n;
    uint16_t family = 0;
    int32_t r = (len < sizeof(family)) ? -EINVAL : espix_um_copyin(c->p->as, &family, uaddr, sizeof(family));
    if (r == 0 && family == AF_UNSPEC) {
        return espix_unix_connect(s->un, NULL, false, -1);
    }
    r = (r == 0) ? name_of(c, uaddr, len, &n) : r;
    return (r == 0) ? espix_unix_connect(s->un, &n, !s->nonblock, until(s->snd_us)) : r;
}

int32_t um_unix_accept(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t ulen, uint32_t flags)
{
    espix_unix_t *un;
    espix_unix_name_t peer;
    int32_t r = espix_unix_accept(s->un, &un, !s->nonblock, until(s->rcv_us));
    if (r != 0) {
        return r;
    }
    (void)espix_unix_name(un, true, &peer);
    espix_um_sock_t *const n = wrap(un, (flags & LX_SOCK_NONBLOCK) != 0);
    if (n == NULL) {
        return -ENOMEM;
    }
    r = name_reply(c, uaddr, ulen, &peer);
    if (r != 0) {
        um_sock_close(n);
        return r;
    }
    return um_sock_install(c, n, (flags & LX_SOCK_CLOEXEC) != 0);
}

int32_t um_unix_name(um_call_t *c, espix_um_sock_t *s, bool peer, uint32_t uaddr, uint32_t ulen)
{
    espix_unix_name_t n;
    const int32_t r = espix_unix_name(s->un, peer, &n);
    return (r == 0) ? name_reply(c, uaddr, ulen, &n) : r;
}

int32_t um_unix_send(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                     uint32_t uto, uint32_t tolen)
{
    const bool stream = s->type == SOCK_STREAM;
    const bool block  = !s->nonblock && !(flags & LX_MSG_DONTWAIT);
    const int64_t deadline = until(s->snd_us);
    espix_unix_name_t to;
    uint32_t done = 0;
    int32_t  r    = 0;
    if (uto != 0 && s->type != LX_SOCK_SEQPACKET && (r = name_of(c, uto, tolen, &to)) != 0) {
        return r;
    }
    if (!stream && len > UM_DGRAM_MAX) {
        return -EMSGSIZE;
    }
    if (stream && len == 0) {
        return espix_unix_name(s->un, true, &to);
    }
    do {
        const uint32_t n = stream ? MIN(len - done, PIECE) : len;
        espix_unix_msg_t *const m = espix_unix_msg_new(n);
        if (m == NULL) {
            r = -ENOMEM;
            break;
        }
        r = um_data_copy(c, d, done, espix_unix_msg_data(m), n, true);
        r = (r == 0) ? espix_unix_send(s->un, (uto != 0) ? &to : NULL, m, block, deadline) : r;
        if (r != 0) {
            espix_unix_msg_free(m);
            break;
        }
        done += n;
    } while (done < len);
    if (done == 0 && r == -EPIPE && stream && !(flags & LX_MSG_NOSIGNAL)) {
        um_raise(c, SIGPIPE);
    }
    return (done > 0) ? (int32_t)done : r;
}

static int put(void *ctx, uint32_t at, const void *src, uint32_t n)
{
    const place_t *const p = ctx;
    return um_data_copy(p->c, p->d, at, (void *)(uintptr_t)src, n, false);
}

static int32_t receive(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                       espix_unix_rx_t *rx)
{
    place_t at = { c, d };
    *rx = (espix_unix_rx_t){ .want = len, .peek = (flags & LX_MSG_PEEK) != 0, .all = (flags & LX_MSG_WAITALL) != 0,
                             .put = put, .ctx = &at };
    const int32_t n = espix_unix_recv(s->un, rx, !s->nonblock && !(flags & LX_MSG_DONTWAIT), until(s->rcv_us));
    return (n >= 0 && (flags & LX_MSG_TRUNC) && s->type != SOCK_STREAM) ? (int32_t)rx->whole : n;
}

int32_t um_unix_recvfrom(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                         uint32_t ufrom, uint32_t ufromlen)
{
    espix_unix_rx_t rx;
    const uint32_t none = 0;
    const int32_t n = receive(c, s, d, len, flags, &rx);
    const int32_t r = (n < 0 || ufrom == 0 || ufromlen == 0) ? 0
                    : (rx.from.len > 0) ? name_reply(c, ufrom, ufromlen, &rx.from)
                                        : espix_um_copyout(c->p->as, ufromlen, &none, sizeof(none));
    return (r != 0) ? r : n;
}

int32_t um_unix_recvmsg(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                        struct espix_msghdr *m)
{
    espix_unix_rx_t rx;
    const int32_t n = receive(c, s, d, len, flags, &rx);
    if (n < 0) {
        return n;
    }
    int32_t r = 0;
    if (m->name != 0) {
        r = name_out(c, m->name, m->namelen, &rx.from, &m->namelen);
        m->namelen = (rx.from.len > 0) ? m->namelen : 0;
    }
    m->controllen = 0;
    m->flags      = (s->type != SOCK_STREAM && rx.whole > len) ? LX_MSG_TRUNC : 0;
    return (r != 0) ? r : n;
}

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

enum {
    REUSEADDR = 2, TYPE = 3, SOCK_ERR = 4, BROADCAST = 6, SNDBUF = 7, RCVBUF = 8, KEEPALIVE = 9, LINGER = 13,
    REUSEPORT = 15, PEERCRED = 17, ACCEPTCONN = 30, PROTOCOL = 38, DOMAIN = 39,
};

/* One the socket has no use for, and Linux takes. */
static bool taken(int name)
{
    return name == REUSEADDR || name == BROADCAST || name == SNDBUF || name == RCVBUF || name == KEEPALIVE ||
           name == LINGER || name == REUSEPORT;
}

int32_t um_unix_setopt(int level, int name)
{
    return (level != LX_SOL_SOCKET) ? -EOPNOTSUPP : taken(name) ? 0 : -ENOPROTOOPT;
}

int32_t um_unix_getopt(espix_um_sock_t *s, int level, int name, void *v, uint32_t *len)
{
    if (level != LX_SOL_SOCKET) {
        return -EOPNOTSUPP;
    }
    if (name == PEERCRED) {
        struct espix_ucred cred;
        espix_unix_peercred(s->un, &cred);
        *len = MIN(*len, (uint32_t)sizeof(cred));
        memcpy(v, &cred, *len);
        return 0;
    }
    int32_t is;
    switch (name) {
    case TYPE:       is = s->type; break;
    case SOCK_ERR:   is = lx_errno(espix_unix_error(s->un)); break;
    case ACCEPTCONN: is = espix_unix_listening(s->un); break;
    case DOMAIN:     is = LX_AF_UNIX; break;
    case SNDBUF:
    case RCVBUF:     is = BUF_SIZE; break;
    case PROTOCOL:   is = 0; break;
    default:
        if (!taken(name)) {
            return -ENOPROTOOPT;
        }
        is = 0;
    }
    *len = MIN(*len, (uint32_t)sizeof(is));
    memcpy(v, &is, *len);
    return 0;
}

/* ------------------------------------------------------------------ */
/* poll                                                                */
/* ------------------------------------------------------------------ */

static bool also_begin(void *arg)
{
    um_unix_poll_t *const p = arg;
    return espix_unix_poll_begin(p->p, p->n, p->fd);
}

static bool also_end(void *arg)
{
    um_unix_poll_t *const p = arg;
    return espix_unix_poll_end(p->p, p->n);
}

int um_unix_poll(um_unix_poll_t *p, struct pollfd *k, uint32_t nfds, int ms)
{
    bool others = false;
    for (uint32_t i = 0; i < nfds; i++) {
        others |= k[i].fd >= 0;
    }
    if (others) {
        /* Beside lwIP's sockets and devices it is IDF's select that waits, and it knows descriptors only. */
        const espix_poll_also_t also = { also_begin, also_end, p };
        p->fd   = (ms != 0) ? espix_fs_wake_create() : -1;
        k[nfds] = (struct pollfd){ .fd = p->fd, .events = POLLIN };
        const int r = espix_abi_poll_also(k, nfds + 1, ms, &also);
        const int why = errno;
        espix_fs_wake_close(p->fd);
        return (r < 0) ? -why : 0;
    }
    const int64_t end = (ms >= 0) ? esp_timer_get_time() + (int64_t)ms * 1000 : -1;
    p->fd = -1;
    for (;;) {
        const bool there = also_begin(p);
        const int64_t left = (end >= 0) ? end - esp_timer_get_time() : 1000000;
        if (!there && left > 0) {
            (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE,
                                          (TickType_t)espix_ticks_from_us(MIN(left, 1000000), configTICK_RATE_HZ, portMAX_DELAY));
        }
        if (also_end(p) || (end >= 0 && esp_timer_get_time() >= end)) {
            return 0;
        }
        if (espix_sigcheck_mask() != 0) {
            return -EINTR;
        }
    }
}
