/*
 * What the syscall files share (umode_sys.c, umode_net.c, umode_gfx.c): a call's context and the descriptor table.
 */
#pragma once

#include <errno.h>
#include <signal.h>

#include "espix_posix.h"

typedef struct {
    espix_um_thread_t *t;
    espix_um_proc_t   *p;
    void              *f;     /* a U-mode app's frame (RvExcFrame); NULL without an address space */
    const uint32_t    *a;     /* a0-a5 */
} um_call_t;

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

/* The errno a kernel call left, as a syscall result. */
static inline int32_t um_kret(int r)
{
    return (r < 0) ? -errno : r;
}

espix_um_fd_t *um_fd_get(espix_um_proc_t *p, uint32_t fd);
/* e into the lowest free number from `from`; the number, or -EMFILE. */
int um_fd_install(espix_um_proc_t *p, const espix_um_fd_t *e, uint32_t from);
int um_fd_release(espix_um_fd_t *e);
/* A kernel descriptor into the table, closed if there is no room; and one out of it, closed. */
int32_t um_fd_add(espix_um_proc_t *p, int kfd, bool cloexec);
int um_fd_close(espix_um_proc_t *p, uint32_t fd);

/* Sockets (umode_net.c): read, write and fcntl on descriptor fd, and a descriptor's reference dropped. */
int32_t um_sock_read(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len);
int32_t um_sock_write(um_call_t *c, uint32_t fd, uint32_t uva, uint32_t len);
/* The same, from and to kernel memory. */
int32_t um_sock_kread(um_call_t *c, uint32_t fd, void *buf, uint32_t len);
int32_t um_sock_kwrite(um_call_t *c, uint32_t fd, const void *buf, uint32_t len);
int32_t um_sock_fcntl(um_call_t *c, uint32_t fd, int cmd, uint32_t arg);
int     um_sock_close(espix_um_sock_t *s);

#define UM_NET_SYS_DECL_(lname) int32_t um_sys_##lname(um_call_t *c);
UM_NET_SYS_DECL_(socket)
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
UM_NET_SYS_DECL_(getifaddrs)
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
UM_NET_SYS_DECL_(audio_open)
UM_NET_SYS_DECL_(audio_write)
UM_NET_SYS_DECL_(audio_ctl)
UM_NET_SYS_DECL_(audio_close)
#endif
#undef UM_NET_SYS_DECL_
