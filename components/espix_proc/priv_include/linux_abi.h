/*
 * Linux's values, which an app's syscalls carry (asm-generic's, as rv32 has them), and their
 * conversion to and from the kernel's: the toolchain libc's errno, open flags and clocks, IDF's
 * poll bits and termios, lwIP's socket options and sockaddrs. Signals need none (signal.h).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "espix_syscall.h"

#define LX_EDEADLK   35
#define LX_ENOSYS    38
#define LX_ENOTSUP   95
#define LX_ETIMEDOUT 110

#define LX_O_ACCMODE   0x3
#define LX_O_CREAT     0x40
#define LX_O_EXCL      0x80
#define LX_O_NOCTTY    0x100
#define LX_O_TRUNC     0x200
#define LX_O_APPEND    0x400
#define LX_O_NONBLOCK  0x800
#define LX_O_DSYNC     0x1000
#define LX_O_DIRECTORY 0x10000
#define LX_O_NOFOLLOW  0x20000
#define LX_O_CLOEXEC   0x80000

#define LX_MFD_CLOEXEC       0x1
#define LX_MFD_ALLOW_SEALING 0x2
#define LX_MFD_EXEC          0x10

#define LX_AT_FDCWD      (-100)
#define LX_AT_NOFOLLOW   0x100
#define LX_AT_REMOVEDIR  0x200
#define LX_AT_FOLLOW     0x400
#define LX_AT_EMPTY_PATH 0x1000

#define LX_RENAME_NOREPLACE 1u

#define LX_F_DUPFD_CLOEXEC 1030

/* A 32-bit Linux's commands for the locks with 64-bit offsets: a process's, and an open file's. */
#define LX_F_GETLK      12
#define LX_F_SETLK      13
#define LX_F_SETLKW     14
#define LX_F_OFD_GETLK  36
#define LX_F_OFD_SETLK  37
#define LX_F_OFD_SETLKW 38
#define LX_F_RDLCK 0
#define LX_F_WRLCK 1
#define LX_F_UNLCK 2

#define LX_LOCK_SH 1
#define LX_LOCK_EX 2
#define LX_LOCK_NB 4
#define LX_LOCK_UN 8

#define LX_TIMER_ABSTIME 1
#define LX_CLOCK_PROCESS_CPUTIME_ID 2
#define LX_CLOCK_THREAD_CPUTIME_ID  3

#define LX_P_ALL  0
#define LX_P_PID  1
#define LX_P_PGID 2
#define LX_WNOHANG   0x1
#define LX_WSTOPPED  0x2
#define LX_WEXITED   0x4
#define LX_WCONTINUED 0x8
#define LX_CLD_EXITED  1
#define LX_CLD_KILLED  2
#define LX_CLD_STOPPED 5

#define LX_SI_USER   0
#define LX_SI_KERNEL 0x80
#define LX_SI_QUEUE  (-1)
#define LX_SI_TKILL  (-6)

#define LX_SCHED_OTHER 0
#define LX_SCHED_FIFO  1
#define LX_SCHED_RR    2

#define LX_AF_NETLINK 16
#define LX_AF_UNIX        1
#define LX_SOCK_SEQPACKET 5
#define LX_SOL_SOCKET     1
/* socket()'s and accept4()'s type flags are the open flags'. */
#define LX_SOCK_NONBLOCK LX_O_NONBLOCK
#define LX_SOCK_CLOEXEC  LX_O_CLOEXEC

/* send()'s and recv()'s flags, for the sockets that are not lwIP's. */
#define LX_MSG_PEEK         0x0002
#define LX_MSG_CTRUNC       0x0008
#define LX_MSG_TRUNC        0x0020
#define LX_MSG_DONTWAIT     0x0040
#define LX_MSG_WAITALL      0x0100
#define LX_MSG_NOSIGNAL     0x4000
#define LX_MSG_CMSG_CLOEXEC 0x40000000

#define LX_SCM_RIGHTS      1
#define LX_SCM_CREDENTIALS 2

/* A kernel errno as Linux's, and a syscall's result with it: -errno, or anything else as it is. */
int lx_errno(int e);

static inline int32_t lx_result(int32_t r)
{
    return (r < 0 && r > -4096) ? -lx_errno(-r) : r;
}

/* open()'s and F_SETFL's flags for the kernel's open(), O_DIRECTORY and O_CLOEXEC left out; and back, for F_GETFL. */
int      lx_open_in(uint32_t flags);
uint32_t lx_open_out(int flags);

/* The kernel's clock for a Linux one; false for one it does not keep. */
bool lx_clock(uint32_t clock, clockid_t *k);

uint8_t lx_dirent_type(uint8_t type);

#define LX_POLLIN     0x001
#define LX_POLLPRI    0x002
#define LX_POLLOUT    0x004
#define LX_POLLERR    0x008
#define LX_POLLHUP    0x010
#define LX_POLLNVAL   0x020
#define LX_POLLRDNORM 0x040
#define LX_POLLWRNORM 0x100
#define LX_POLLRDHUP  0x2000
#define LX_POLL_ERRS  0x038     /* POLLERR, POLLHUP, POLLNVAL: reported unasked */
short lx_poll_in(short events);
short lx_poll_out(short events);

struct termios;
void lx_termios_in(const struct espix_termios *l, struct termios *k);
void lx_termios_out(const struct termios *k, struct espix_termios *l);

/* lwIP's level and name for a Linux socket option; false for one lwIP has not. */
bool lx_sockopt(int *level, int *name);
int  lx_msg_in(int flags);

/* A sockaddr's first two bytes are its family; lwIP's are its length and its family. */
void lx_sockaddr_in(void *addr, size_t len);
void lx_sockaddr_out(void *addr);

/* getaddrinfo()'s hints and errors: AI_* as musl and glibc number them, and lwIP's codes as ESPIX_EAI's. */
int     lx_ai_flags_in(int flags);
int32_t lx_eai(int eai);
