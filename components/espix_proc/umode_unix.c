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
    uint8_t a[NAME_AT + ESPIX_UNIX_PATH + 1] = { (n->family != 0) ? n->family : LX_AF_UNIX, 0 };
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
    *s = (espix_um_sock_t){ .kfd = -1, .un = un, .refs = 1, .type = espix_unix_type(un), .nonblock = nonblock,
                             .no = um_sock_no() };
    espix_unix_held_by(un, &s->refs);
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

/* ------------------------------------------------------------------ */
/* Netlink                                                             */
/* ------------------------------------------------------------------ */

#define NL_REQUEST_MAX 4096u
#define NL_ANSWER_MAX  8192u        /* what musl and BusyBox read at once */

/* struct sockaddr_nl past its family: a pad, the port and no groups. */
static espix_unix_name_t netlink_name(uint32_t port)
{
    espix_unix_name_t n = { .family = LX_AF_NETLINK, .len = 10 };
    memcpy(n.text + 2, &port, sizeof(port));
    return n;
}

/* A pair of datagram sockets, one end the app's: what it sends is answered through the other before the call returns. */
int32_t um_netlink_socket(um_call_t *c)
{
    const uint32_t type = c->a[1] & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC);
    espix_unix_t *un[2];
    if ((type != SOCK_RAW && type != SOCK_DGRAM) || c->a[2] != 0) {
        return (c->a[2] != 0) ? -EPROTONOSUPPORT : -ESOCKTNOSUPPORT;
    }
    const int r = espix_unix_pair(SOCK_DGRAM, un);
    if (r != 0) {
        return r;
    }
    espix_um_sock_t *const s = wrap(un[0], (c->a[1] & LX_SOCK_NONBLOCK) != 0);
    if (s == NULL) {
        espix_unix_close(un[1]);
        return -ENOMEM;
    }
    s->nl      = un[1];
    s->nl_port = (uint32_t)c->t->slot->info.pid;
    return um_sock_install(c, s, (c->a[1] & LX_SOCK_CLOEXEC) != 0);
}

static int32_t netlink_addr(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t len, bool bind)
{
    uint32_t a[3];
    const int32_t r = (len < sizeof(a)) ? -EINVAL : espix_um_copyin(c->p->as, a, uaddr, sizeof(a));
    if (r != 0 || (a[0] & 0xffff) != LX_AF_NETLINK) {
        return (r != 0) ? r : -EINVAL;
    }
    if (a[2] != 0) {
        return -EOPNOTSUPP;         /* nothing is told of changes */
    }
    s->nl_port = (bind && a[1] != 0) ? a[1] : s->nl_port;
    return 0;
}

static int32_t netlink_send(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len)
{
    if (len > NL_REQUEST_MAX) {
        return -EMSGSIZE;
    }
    uint8_t *const buf = heap_caps_malloc(NL_REQUEST_MAX + NL_ANSWER_MAX, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return -ENOBUFS;
    }
    int32_t r = um_data_copy(c, d, 0, buf, len, true);
    if (r == 0) {
        static const struct espix_ucred kernel;
        const uint32_t n = espix_proc_rtnl(buf, len, s->nl_port, c->t->slot->info.uid == 0, buf + NL_REQUEST_MAX, NL_ANSWER_MAX);
        espix_unix_msg_t *const m = (n > 0) ? espix_unix_msg_new(n) : NULL;
        if (m != NULL) {
            memcpy(espix_unix_msg_data(m), buf + NL_REQUEST_MAX, n);
            espix_unix_msg_load(m, NULL, &kernel);
            if (espix_unix_send(s->nl, NULL, m, false, -1) != 0) {
                espix_unix_msg_free(m);
                r = -ENOBUFS;
            }
        } else if (n > 0) {
            r = -ENOBUFS;
        }
    }
    free(buf);
    return (r == 0) ? (int32_t)len : r;
}

/* ------------------------------------------------------------------ */
/* /dev/net/tun                                                        */
/* ------------------------------------------------------------------ */

static const espix_proc_tun_t *s_tun;

void espix_proc_set_tun(const espix_proc_tun_t *ops)
{
    s_tun = ops;
}

/* As a netlink socket is, a pair of datagram sockets: what the kernel puts in the other end, the app reads a packet at a time. */
int32_t um_tun_open(um_call_t *c, uint32_t flags)
{
    enum { ROOM = 256 * 1024 };     /* more than a TCP connection sends at once: what does not fit is lost */
    espix_unix_t *un[2];
    const int r = (s_tun == NULL) ? -ENODEV : espix_unix_pair(SOCK_DGRAM, un);
    if (r != 0) {
        return r;
    }
    espix_um_sock_t *const s = wrap(un[0], (flags & LX_O_NONBLOCK) != 0);
    if (s == NULL) {
        espix_unix_close(un[1]);
        return -ENOMEM;
    }
    s->nl     = un[1];
    s->is_tun = true;
    espix_unix_set_room(un[0], ROOM);
    return um_sock_install(c, s, (flags & LX_O_CLOEXEC) != 0);
}

void um_tun_close(espix_um_sock_t *s)
{
    if (s->tun != NULL) {
        espix_proc_nokill_enter();
        s_tun->remove(s->tun);
        espix_proc_nokill_leave();
    }
}

bool espix_proc_tun_give(espix_unix_t *app, size_t len, void (*fill)(void *data, void *ctx), void *ctx)
{
    static const struct espix_ucred kernel;
    espix_unix_msg_t *const m = espix_unix_msg_new(len);
    if (m == NULL) {
        return false;
    }
    fill(espix_unix_msg_data(m), ctx);
    espix_unix_msg_load(m, NULL, &kernel);
    const bool sent = espix_unix_send(app, NULL, m, false, -1) == 0;
    if (!sent) {
        espix_unix_msg_free(m);
    }
    return sent;
}

static int32_t tun_write(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len)
{
    void *data;
    if (s->tun == NULL || len == 0) {
        return (s->tun == NULL) ? -EBADFD : -EINVAL;
    }
    espix_proc_nokill_enter();
    void *const p = s_tun->packet(len, &data);
    int32_t     r = (p == NULL) ? -ENOMEM : um_data_copy(c, d, 0, data, len, true);
    if (p != NULL && r != 0) {
        s_tun->drop(p);
    }
    r = (r == 0) ? s_tun->send(s->tun, p) : r;
    espix_proc_nokill_leave();
    return (r == 0) ? (int32_t)len : r;
}

int32_t um_tun_ioctl(um_call_t *c, espix_um_sock_t *s, uint32_t req, uint32_t uva)
{
    const uint32_t     can = ESPIX_IFF_TUN | ESPIX_IFF_NO_PI;
    const uint16_t     is  = can;
    struct espix_ifreq q   = { 0 };
    uint16_t           flags;
    int32_t            r;
    switch (req) {
    case ESPIX_TUNGETFEATURES:
        return espix_um_copyout(c->p->as, uva, &can, sizeof(can));
    case ESPIX_TUNGETIFF:
        if (s->tun == NULL) {
            return -EBADFD;
        }
        s_tun->name(s->tun, q.name);
        break;
    case ESPIX_TUNSETIFF:
        r = espix_um_copyin(c->p->as, &q, uva, sizeof(q));
        memcpy(&flags, q.data, sizeof(flags));
        q.name[sizeof(q.name) - 1] = '\0';
        if (r != 0 || c->t->slot->info.uid != 0 || flags != is) {
            return (r != 0) ? r : (c->t->slot->info.uid != 0) ? -EPERM : -EINVAL;
        }
        espix_proc_nokill_enter();
        r = s_tun->add(q.name, s->nl, &s->tun);
        espix_proc_nokill_leave();
        if (r != 0) {
            return r;
        }
        break;
    default:
        return -EINVAL;
    }
    memset(q.data, 0, sizeof(q.data));
    memcpy(q.data, &is, sizeof(is));
    return espix_um_copyout(c->p->as, uva, &q, sizeof(q));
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
    if (s->nl != NULL) {
        return netlink_addr(c, s, uaddr, len, true);
    }
    int32_t r = name_in(c, uaddr, len, &n, path);
    if (r != 0 || n.len == 0) {
        return (r != 0) ? r : bind_any(s);
    }
    r = espix_unix_bind_begin(s->un);
    if (r != 0) {
        return r;
    }
    if (is_path(&n)) {
        r = um_kret(espix_fs_mknod(path, S_IFSOCK | (0777 & ~espix_proc_umask()), &n.id));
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
    if (s->nl != NULL) {
        return netlink_addr(c, s, uaddr, len, false);
    }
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
    espix_unix_name_t n = netlink_name(peer ? 0 : s->nl_port);
    const int32_t r = (s->nl != NULL) ? 0 : espix_unix_name(s->un, peer, &n);
    return (r == 0) ? name_reply(c, uaddr, ulen, &n) : r;
}

/* ------------------------------------------------------------------ */
/* What goes beside the bytes                                          */
/* ------------------------------------------------------------------ */

#define CONTROL_MAX 4096u
#define PASSED_MAX  253         /* descriptors in one message, as Linux has it */
#define ALIGNED(n)  (((n) + 3u) & ~3u)
#define HDR         ((uint32_t)sizeof(struct espix_cmsghdr))

typedef struct {
    espix_unix_load_t l;        /* first: it is all unix.c sees */
    uint32_t          n;
    espix_unix_t     *socks[PASSED_MAX];
    espix_um_fd_t     fds[];
} load_t;

typedef struct {
    load_t            *load;
    struct espix_ucred who;
    bool               has_who;
} control_t;

static void load_drop(espix_unix_load_t *l)
{
    load_t *const load = (load_t *)l;
    for (uint32_t i = 0; i < load->n; i++) {
        (void)um_fd_release(&load->fds[i]);
    }
    free(load);
}

/* The descriptors of one SCM_RIGHTS, added to those of any before it. */
static int32_t rights_in(um_call_t *c, control_t *ctl, const int32_t *fds, uint32_t n)
{
    const uint32_t had = (ctl->load != NULL) ? ctl->load->n : 0;
    if (had + n > PASSED_MAX) {
        return -EINVAL;
    }
    load_t *const load = heap_caps_realloc(ctl->load, sizeof(*load) + (had + n) * sizeof(load->fds[0]), MALLOC_CAP_SPIRAM);
    if (load == NULL) {
        return -ENOMEM;
    }
    if (had == 0) {
        *load = (load_t){ .l = { .drop = load_drop } };
    }
    load->l.socks = load->socks;
    ctl->load     = load;
    int32_t r = 0;
    for (uint32_t i = 0; r == 0 && i < n; i++) {
        espix_um_fd_t *const e = &load->fds[load->n];
        r = um_fd_share(c, (uint32_t)fds[i], e);
        if (r == 0) {
            load->n++;
            if (e->kind == ESPIX_UM_FD_SOCK && e->sock->un != NULL) {
                load->socks[load->l.nsocks++] = e->sock->un;
            }
        }
    }
    return r;
}

/* Only root may be someone else. */
static int32_t who_in(um_call_t *c, control_t *ctl, const void *data)
{
    const espix_proc_slot_t *const slot = c->t->slot;
    memcpy(&ctl->who, data, sizeof(ctl->who));
    ctl->has_who = true;
    return (slot->info.uid == 0 || (ctl->who.pid == slot->info.pid && ctl->who.uid == slot->info.uid && ctl->who.gid == slot->info.gid))
               ? 0 : -EPERM;
}

static int32_t control_in(um_call_t *c, uint32_t uva, uint32_t len, control_t *ctl)
{
    *ctl = (control_t){ 0 };
    if (uva == 0 || len == 0) {
        return 0;
    }
    if (len > CONTROL_MAX) {
        return -ENOBUFS;
    }
    uint8_t *const buf = malloc(len);
    if (buf == NULL) {
        return -ENOMEM;
    }
    int32_t r = espix_um_copyin(c->p->as, buf, uva, len);
    for (uint32_t at = 0; r == 0 && len - at >= HDR; ) {
        const struct espix_cmsghdr *const h = (const void *)(buf + at);
        const void *const data = buf + at + HDR;
        if (h->len < HDR || h->len > len - at) {
            r = -EINVAL;
        } else if (h->level != LX_SOL_SOCKET) {
            /* for another protocol */
        } else if (h->type == LX_SCM_RIGHTS) {
            r = rights_in(c, ctl, data, (h->len - HDR) / 4);
        } else {
            r = (h->type == LX_SCM_CREDENTIALS && h->len == HDR + sizeof(ctl->who)) ? who_in(c, ctl, data) : -EINVAL;
        }
        at += (r == 0) ? MIN(ALIGNED(h->len), len - at) : 0;
    }
    free(buf);
    if (r != 0 && ctl->load != NULL) {
        load_drop(&ctl->load->l);
    }
    return r;
}

/* The app's room for control records, and how much of it is used. */
typedef struct {
    uint32_t uva, room, used;
    uint32_t flags;             /* MSG_CTRUNC, when something had none */
} records_t;

static int32_t record_out(um_call_t *c, records_t *o, int32_t type, const void *data, uint32_t len)
{
    const uint32_t left = o->room - o->used;
    if (left < HDR) {
        o->flags |= LX_MSG_CTRUNC;
        return 0;
    }
    if (left - HDR < len) {
        o->flags |= LX_MSG_CTRUNC;
        len = left - HDR;
    }
    const struct espix_cmsghdr h = { .len = HDR + len, .level = LX_SOL_SOCKET, .type = type };
    int32_t r = espix_um_copyout(c->p->as, o->uva + o->used, &h, sizeof(h));
    r = (r == 0) ? espix_um_copyout(c->p->as, o->uva + o->used + HDR, data, len) : r;
    o->used += MIN(ALIGNED(HDR + len), left);
    return r;
}

/* What of a load there is room for becomes the process's own; the rest is closed. */
static int32_t rights_out(um_call_t *c, records_t *o, load_t *load, bool cloexec)
{
    const uint32_t left = o->room - o->used;
    const uint32_t fit  = (left < HDR) ? 0 : MIN((left - HDR) / 4, load->n);
    int32_t  fds[ESPIX_UM_FDS];
    uint32_t n = 0;
    while (n < MIN(fit, (uint32_t)ESPIX_UM_FDS)) {
        load->fds[n].cloexec = cloexec;
        fds[n] = um_fd_install(c->p, &load->fds[n], 0);
        if (fds[n] < 0) {
            break;
        }
        load->fds[n++] = (espix_um_fd_t){ 0 };
    }
    const int32_t r = (n > 0) ? record_out(c, o, LX_SCM_RIGHTS, fds, n * 4) : 0;
    o->flags |= (n < load->n) ? LX_MSG_CTRUNC : 0;
    load_drop(&load->l);
    return r;
}

/* ------------------------------------------------------------------ */
/* Moving data                                                         */
/* ------------------------------------------------------------------ */

static int32_t send_with(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                         uint32_t uto, uint32_t tolen, control_t *ctl)
{
    const bool stream = s->type == SOCK_STREAM;
    const bool block  = !s->nonblock && !(flags & LX_MSG_DONTWAIT);
    const int64_t deadline = until(s->snd_us);
    espix_unix_name_t to;
    uint32_t done = 0;
    int32_t  r    = 0;
    if (s->nl != NULL) {
        return s->is_tun ? tun_write(c, s, d, len) : netlink_send(c, s, d, len);
    }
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
        espix_unix_msg_load(m, (ctl->load != NULL) ? &ctl->load->l : NULL, ctl->has_who ? &ctl->who : NULL);
        r = um_data_copy(c, d, done, espix_unix_msg_data(m), n, true);
        r = (r == 0) ? espix_unix_send(s->un, (uto != 0) ? &to : NULL, m, block, deadline) : r;
        if (r != 0) {
            espix_unix_msg_free(m);
            break;
        }
        ctl->load = NULL;           /* with the first of a stream's pieces */
        done += n;
    } while (done < len);
    if (done == 0 && r == -EPIPE && stream && !(flags & LX_MSG_NOSIGNAL)) {
        um_raise(c, SIGPIPE);
    }
    return (done > 0) ? (int32_t)done : r;
}

int32_t um_unix_send(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                     uint32_t uto, uint32_t tolen)
{
    control_t none = { 0 };
    return send_with(c, s, d, len, flags, uto, tolen, &none);
}

int32_t um_unix_sendmsg(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                        const struct espix_msghdr *m)
{
    control_t ctl;
    int32_t r = control_in(c, m->control, m->controllen, &ctl);
    if (r != 0) {
        return r;
    }
    r = send_with(c, s, d, len, flags, m->name, m->namelen, &ctl);
    if (ctl.load != NULL) {
        load_drop(&ctl.load->l);
    }
    return r;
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
    if (s->is_tun && s->tun == NULL) {
        *rx = (espix_unix_rx_t){ 0 };
        return -EBADFD;
    }
    *rx = (espix_unix_rx_t){ .want = len, .peek = (flags & LX_MSG_PEEK) != 0, .all = (flags & LX_MSG_WAITALL) != 0,
                             .one = s->creds, .put = put, .ctx = &at };
    const int32_t n = espix_unix_recv(s->un, rx, !s->nonblock && !(flags & LX_MSG_DONTWAIT), until(s->rcv_us));
    if (s->nl != NULL) {
        rx->from = netlink_name(0);
    }
    return (n >= 0 && (flags & LX_MSG_TRUNC) && s->type != SOCK_STREAM) ? (int32_t)rx->whole : n;
}

int32_t um_unix_recvfrom(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                         uint32_t ufrom, uint32_t ufromlen)
{
    espix_unix_rx_t rx;
    const uint32_t none = 0;
    const int32_t n = receive(c, s, d, len, flags, &rx);
    if (rx.load != NULL) {
        load_drop(rx.load);         /* nobody asked for them */
    }
    const int32_t r = (n < 0 || ufrom == 0 || ufromlen == 0) ? 0
                    : (rx.from.len > 0) ? name_reply(c, ufrom, ufromlen, &rx.from)
                                        : espix_um_copyout(c->p->as, ufromlen, &none, sizeof(none));
    return (r != 0) ? r : n;
}

int32_t um_unix_recvmsg(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                        struct espix_msghdr *m)
{
    espix_unix_rx_t rx;
    records_t o = { .uva = m->control, .room = (m->control != 0) ? m->controllen : 0 };
    const int32_t n = receive(c, s, d, len, flags, &rx);
    int32_t r = 0;
    if (n >= 0 && m->name != 0) {
        r = name_out(c, m->name, m->namelen, &rx.from, &m->namelen);
        m->namelen = (rx.from.len > 0) ? m->namelen : 0;
    }
    if (n >= 0 && r == 0 && s->creds) {
        r = record_out(c, &o, LX_SCM_CREDENTIALS, &rx.who, sizeof(rx.who));
    }
    if (rx.load != NULL && (n < 0 || r != 0)) {
        load_drop(rx.load);
    } else if (rx.load != NULL) {
        r = rights_out(c, &o, (load_t *)rx.load, (flags & LX_MSG_CMSG_CLOEXEC) != 0);
    }
    m->controllen = o.used;
    m->flags      = o.flags | (flags & LX_MSG_CMSG_CLOEXEC) | ((n >= 0 && s->type != SOCK_STREAM && rx.whole > len) ? LX_MSG_TRUNC : 0);
    return (r != 0) ? r : n;
}

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

enum {
    REUSEADDR = 2, TYPE = 3, SOCK_ERR = 4, BROADCAST = 6, SNDBUF = 7, RCVBUF = 8, KEEPALIVE = 9, LINGER = 13,
    REUSEPORT = 15, PASSCRED = 16, PEERCRED = 17, ACCEPTCONN = 30, PROTOCOL = 38, DOMAIN = 39,
};

/* One the socket has no use for, and Linux takes. */
static bool taken(int name)
{
    return name == REUSEADDR || name == BROADCAST || name == SNDBUF || name == RCVBUF || name == KEEPALIVE ||
           name == LINGER || name == REUSEPORT;
}

int32_t um_unix_setopt(espix_um_sock_t *s, int level, int name, int32_t v)
{
    if (level == LX_SOL_SOCKET && name == PASSCRED) {
        s->creds = v != 0;
        return 0;
    }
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
    case DOMAIN:     is = (s->nl != NULL) ? LX_AF_NETLINK : LX_AF_UNIX; break;
    case PASSCRED:   is = s->creds; break;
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
    return espix_unix_poll_begin(p->p, p->n, p->fd, NULL);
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
        if (espix_sigcheck_held() != 0) {
            return -EINTR;
        }
    }
}
