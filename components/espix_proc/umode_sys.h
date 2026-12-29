/*
 * What the syscall files share (umode_sys.c, umode_net.c, umode_gfx.c): a call's context and the descriptor table.
 */
#pragma once

#include <errno.h>
#include <signal.h>

#include "espix_posix.h"
#include "espix_syscall.h"
#include "espix_unix.h"

typedef struct {
    espix_um_thread_t *t;
    espix_um_proc_t   *p;
    void              *f;     /* a U-mode app's frame (RvExcFrame); NULL without an address space */
    const uint32_t    *a;     /* a0-a5 */
} um_call_t;

/* Each call's place in the header's order, from 1. */
enum {
    UM_NONE_,
#define UM_IDX(name, lname, nr) UM_##name,
    ESPIX_SYSCALLS(UM_IDX)
#undef UM_IDX
    UM_COUNT_
};

/* strace (trace.c): call i, numbered nr, as it starts and once it has answered r (a kernel -errno) after us. */
void um_trace_begin(espix_trace_t *tr, um_call_t *c, unsigned i, uint32_t nr);
void um_trace_end(espix_trace_t *tr, um_call_t *c, unsigned i, uint32_t nr, int32_t r, uint32_t us);

/* An app without an address space: its signals are an M-mode app's, delivered as each call returns. */
static inline bool um_nommu(const um_call_t *c)
{
    return c->p->as == NULL;
}

#include <stdio.h>

/* The session's stream behind std descriptor i, for its reads and writes. */
FILE *um_std_stream(const um_call_t *c, int i);

/* A signal for the calling thread: SIGPIPE from a write that found no reader. */
void um_raise(um_call_t *c, int sig);
/* A signal is due that should end the caller's wait. */
bool um_sig_due(const um_call_t *c);

/* A struct espix_timespec at uva as milliseconds, rounded up; -1 for a NULL. 0 or -errno. */
int32_t um_timeout_in(um_call_t *c, uint32_t uva, int *ms);

/* The errno a kernel call left, as a syscall result. */
static inline int32_t um_kret(int r)
{
    return (r < 0) ? -errno : r;
}

espix_um_fd_t *um_fd_get(espix_um_proc_t *p, uint32_t fd);
/* The terminal behind a std descriptor, or NULL. */
static inline struct espix_tty *um_fd_tty(const espix_proc_slot_t *slot, const espix_um_fd_t *e)
{
    return (e->tty != NULL) ? e->tty : slot->std_tty;
}
/* A descriptor's twin for another process to have: 0, or -errno. */
int32_t um_fd_share(um_call_t *c, uint32_t fd, espix_um_fd_t *out);
/* e into the lowest free number from `from`; the number, or -EMFILE. */
int um_fd_install(espix_um_proc_t *p, const espix_um_fd_t *e, uint32_t from);
int um_fd_release(espix_um_fd_t *e);
/* A kernel descriptor into the table, closed if there is no room; and one out of it, closed. */
int32_t um_fd_add(espix_um_proc_t *p, int kfd, bool cloexec);
int um_fd_close(espix_um_proc_t *p, uint32_t fd);

/* What a call moves: the app's buffers, or the kernel's own when k is set. */
typedef struct {
    const struct espix_iovec *v;
    uint32_t                  n;
    void                     *k;
} um_data_t;
/* n bytes at `at` of it, into k or out of it. */
int32_t um_data_copy(um_call_t *c, const um_data_t *d, uint32_t at, void *k, uint32_t n, bool in);

/* The largest datagram. */
#define UM_DGRAM_MAX 65535u
#define UM_IOV_MAX   1024

/* Sockets (umode_net.c): read, write and fcntl on descriptor fd, and a descriptor's reference dropped. */
int32_t um_sock_read(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len);
int32_t um_sock_write(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len);
/* The same, from and to kernel memory. */
int32_t um_sock_kread(um_call_t *c, uint32_t fd, void *buf, uint32_t len);
int32_t um_sock_kwrite(um_call_t *c, uint32_t fd, const void *buf, uint32_t len);
int32_t um_sock_fcntl(um_call_t *c, uint32_t fd, int cmd, uint32_t arg);
int     um_sock_close(espix_um_sock_t *s);
uint32_t um_sock_no(void);              /* the next socket's number */
/* A descriptor for s, or s closed. */
int32_t um_sock_install(um_call_t *c, espix_um_sock_t *s, bool cloexec);
/* readv() and writev() on a socket whose messages have to stay whole, or a Unix one; -ENOTSOCK for others. */
int32_t um_sock_vec(um_call_t *c, uint32_t fd, uint32_t uiov, uint32_t n, bool out);

/* A Unix socket's part of the calls below (umode_unix.c); flags, levels and names are Linux's. */
int32_t um_unix_socket(um_call_t *c);
int32_t um_netlink_socket(um_call_t *c);
int32_t um_tun_open(um_call_t *c, uint32_t flags);
int32_t um_tun_ioctl(um_call_t *c, espix_um_sock_t *s, uint32_t req, uint32_t uva);
void    um_tun_close(espix_um_sock_t *s);
int32_t um_unix_bind(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t len);
int32_t um_unix_connect(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t len);
int32_t um_unix_accept(um_call_t *c, espix_um_sock_t *s, uint32_t uaddr, uint32_t ulen, uint32_t flags);
int32_t um_unix_name(um_call_t *c, espix_um_sock_t *s, bool peer, uint32_t uaddr, uint32_t ulen);
int32_t um_unix_send(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                     uint32_t uto, uint32_t tolen);
int32_t um_unix_sendmsg(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                        const struct espix_msghdr *m);
int32_t um_unix_recvfrom(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                         uint32_t ufrom, uint32_t ufromlen);
int32_t um_unix_recvmsg(um_call_t *c, espix_um_sock_t *s, const um_data_t *d, uint32_t len, uint32_t flags,
                        struct espix_msghdr *m);
int32_t um_unix_setopt(espix_um_sock_t *s, int level, int name, int32_t v);
int32_t um_unix_getopt(espix_um_sock_t *s, int level, int name, void *v, uint32_t *len);

/* A poll() with Unix sockets among the rest, in k with room for one more: 0, or -errno. Their events are left in p. */
struct pollfd;
typedef struct {
    espix_unix_poll_t *p;
    int                n;
    int                fd;
} um_unix_poll_t;
int um_unix_poll(um_unix_poll_t *p, struct pollfd *k, uint32_t nfds, int ms);

#define UM_NET_SYS_DECL_(lname) int32_t um_sys_##lname(um_call_t *c);
UM_NET_SYS_DECL_(socket)
UM_NET_SYS_DECL_(socketpair)
UM_NET_SYS_DECL_(bind)
UM_NET_SYS_DECL_(listen)
UM_NET_SYS_DECL_(accept)
UM_NET_SYS_DECL_(accept4)
UM_NET_SYS_DECL_(connect)
UM_NET_SYS_DECL_(sendto)
UM_NET_SYS_DECL_(recvfrom)
UM_NET_SYS_DECL_(shutdown)
UM_NET_SYS_DECL_(sendmsg)
UM_NET_SYS_DECL_(recvmsg)
UM_NET_SYS_DECL_(getsockopt)
UM_NET_SYS_DECL_(setsockopt)
UM_NET_SYS_DECL_(getsockname)
UM_NET_SYS_DECL_(getpeername)
UM_NET_SYS_DECL_(ppoll)
UM_NET_SYS_DECL_(pselect6)
UM_NET_SYS_DECL_(getaddrinfo)
UM_NET_SYS_DECL_(getrandom)
UM_NET_SYS_DECL_(ioctl)
/* The screen and audio (umode_gfx.c): U-mode's; an app without an address space calls espix_gfx itself. */
#if CONFIG_ESPIX_UMODE
UM_NET_SYS_DECL_(gfx_open)
UM_NET_SYS_DECL_(gfx_close)
UM_NET_SYS_DECL_(gfx_surface)
UM_NET_SYS_DECL_(gfx_surface_fmt)
UM_NET_SYS_DECL_(gfx_free)
UM_NET_SYS_DECL_(gfx_present)
UM_NET_SYS_DECL_(gfx_attach)
UM_NET_SYS_DECL_(gfx_events)
UM_NET_SYS_DECL_(gfx_window)
UM_NET_SYS_DECL_(gfx_hints)
UM_NET_SYS_DECL_(gfx_draw)
UM_NET_SYS_DECL_(audio_open)
UM_NET_SYS_DECL_(audio_write)
UM_NET_SYS_DECL_(audio_ctl)
UM_NET_SYS_DECL_(audio_close)
#endif
#undef UM_NET_SYS_DECL_
