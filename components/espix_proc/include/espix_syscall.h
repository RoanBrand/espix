/*
 * espix's syscalls: the U-mode half of the app ABI, shared by the kernel and
 * libespix (docs/USER-MODE.md).
 *
 * A number in a7, arguments in a0-a5, the result in a0: negative is -errno. A
 * call Linux has takes Linux's rv32 number and arguments; the rest are numbered
 * from 2048 (tools/syscalls.py checks both, and lists them). Every value and
 * structure that crosses is Linux's too, asm-generic's as rv32 has them: errno,
 * flags, signals, clocks, sockets and termios. The kernel converts them to its
 * own (linux_abi.c).
 */
#pragma once

#include <stdint.h>

/* Linux's calls, by their asm-generic rv32 numbers (the comment names Linux's, where it differs). */
#define ESPIX_SYSCALLS_LINUX(X) \
    X(GETCWD,                 getcwd,                    17)  /* (buf, size): the length with its NUL */ \
    X(DUP,                    dup,                       23)  /* (fd) */ \
    X(DUP3,                   dup3,                      24)  /* (fd, newfd, O_CLOEXEC or 0) */ \
    X(FCNTL,                  fcntl,                     25)  /* (fd, cmd, arg, or struct espix_flock * for a lock); Linux's fcntl64 */ \
    X(IOCTL,                  ioctl,                     29)  /* (fd, request, arg): a socket's FIONBIO and FIONREAD, an interface's SIOCGIF ones on any socket, and a terminal's */ \
    X(MKNODAT,                mknodat,                   33)  /* (dirfd or AT_FDCWD, path, mode, dev): a file, a named pipe or a socket's name */ \
    X(MKDIRAT,                mkdirat,                   34)  /* (dirfd or AT_FDCWD, path, mode) */ \
    X(UNLINKAT,               unlinkat,                  35)  /* (dirfd or AT_FDCWD, path, AT_REMOVEDIR or 0) */ \
    X(STATFS,                 statfs,                    43)  /* (path, sizeof(struct espix_statfs), struct espix_statfs *); Linux's statfs64 */ \
    X(FSTATFS,                fstatfs,                   44)  /* (fd, sizeof(struct espix_statfs), struct espix_statfs *); Linux's fstatfs64 */ \
    X(TRUNCATE,               truncate,                  45)  /* (path, len_lo, len_hi); Linux's truncate64 */ \
    X(FLOCK,                  flock,                     32)  /* (fd, LOCK_*) */ \
    X(FTRUNCATE,              ftruncate,                 46)  /* (fd, len_lo, len_hi); Linux's ftruncate64 */ \
    X(CHDIR,                  chdir,                     49)  /* (path) */ \
    X(FCHDIR,                 fchdir,                    50)  /* (fd of a directory) */ \
    X(SYMLINKAT,              symlinkat,                 36)  /* (target, dirfd or AT_FDCWD, path) */ \
    X(LINKAT,                 linkat,                    37)  /* (dirfd, path, dirfd, new path, AT_SYMLINK_FOLLOW or 0) */ \
    X(UMOUNT2,                umount2,                   39)  /* (path, MNT_FORCE | MNT_DETACH | UMOUNT_NOFOLLOW): EBUSY whatever they say while a file is open */ \
    X(MOUNT,                  mount,                     40)  /* (device, path, filesystem, MS_*, options): a USB volume; root's, or the directory's owner's */ \
    X(FACCESSAT,              faccessat,                 48)  /* (dirfd or AT_FDCWD, path, R_OK | W_OK | X_OK or 0) */ \
    X(FCHMOD,                 fchmod,                    52)  /* (fd, mode) */ \
    X(FCHMODAT,               fchmodat,                  53)  /* (dirfd or AT_FDCWD, path, mode) */ \
    X(FCHOWNAT,               fchownat,                  54)  /* (dirfd or AT_FDCWD, path, uid or -1, gid or -1, flags): root's, or a group the owner holds */ \
    X(FCHOWN,                 fchown,                    55)  /* (fd, uid or -1, gid or -1) */ \
    X(OPENAT,                 openat,                    56)  /* (dirfd or AT_FDCWD, path, flags, mode) */ \
    X(CLOSE,                  close,                     57)  /* (fd) */ \
    X(PIPE2,                  pipe2,                     59)  /* (int fds[2], O_NONBLOCK | O_CLOEXEC) */ \
    X(GETDENTS64,             getdents64,                61)  /* (fd, buf, len): struct espix_dirent records */ \
    X(LLSEEK,                 llseek,                    62)  /* (fd, off_hi, off_lo, uint64_t *pos, whence) */ \
    X(READ,                   read,                      63)  /* (fd, buf, len) */ \
    X(WRITE,                  write,                     64)  /* (fd, buf, len) */ \
    X(READV,                  readv,                     65)  /* (fd, const struct espix_iovec *, count) */ \
    X(WRITEV,                 writev,                    66)  /* (fd, const struct espix_iovec *, count) */ \
    X(PREAD,                  pread,                     67)  /* (fd, buf, len, off_lo, off_hi); Linux's pread64 */ \
    X(PWRITE,                 pwrite,                    68)  /* (fd, buf, len, off_lo, off_hi); Linux's pwrite64 */ \
    X(READLINKAT,             readlinkat,                78)  /* (dirfd or AT_FDCWD, path, buf, len): the target's length, no NUL */ \
    X(SYNC,                   sync,                      81)  /* (): every open file's filesystem, and every ext volume's cache, flushed */ \
    X(FSYNC,                  fsync,                     82)  /* (fd) */ \
    X(CAPGET,                 capget,                    90)  /* (cap_user_header_t, cap_user_data_t): uid 0 holds every capability */ \
    X(EXIT,                   exit,                      93)  /* (status): the calling thread; its tid word is zeroed and woken */ \
    X(EXIT_GROUP,             exit_group,                94)  /* (status): the process */ \
    X(WAITID,                 waitid,                    95)  /* (P_ALL, P_PID or P_PGID, id, siginfo_t * or 0, WEXITED | WNOHANG | WSTOPPED | WNOWAIT, 0) */ \
    X(SET_TID_ADDRESS,        set_tid_address,           96)  /* (word): the caller's tid; the word is zeroed and woken when it ends */ \
    X(SET_ROBUST_LIST,        set_robust_list,           99)  /* (struct espix_robust_list *, 12): the caller's locks to give up when it ends */ \
    X(GET_ROBUST_LIST,        get_robust_list,          100)  /* (0 or the caller's tid, uint32_t *head, uint32_t *len) */ \
    X(GETITIMER,              getitimer,                102)  /* (which, struct espix_itimerval *) */ \
    X(SETITIMER,              setitimer,                103)  /* (which, const struct espix_itimerval *, old) */ \
    X(SCHED_SETPARAM,         sched_setparam,           118)  /* (tid, const int *priority) */ \
    X(SCHED_SETSCHEDULER,     sched_setscheduler,       119)  /* (tid, policy, const int *priority): 1..10 under SCHED_FIFO or SCHED_RR, above the process's own for root; SCHED_OTHER with 0 puts it back */ \
    X(SCHED_GETSCHEDULER,     sched_getscheduler,       120)  /* (tid): SCHED_RR, which every thread is under */ \
    X(SCHED_GETPARAM,         sched_getparam,           121)  /* (tid, int *priority) */ \
    X(SCHED_GETAFFINITY,      sched_getaffinity,        123)  /* (tid, len, uint32_t *mask): both cores */ \
    X(SCHED_YIELD,            sched_yield,              124)  /* () */ \
    X(SCHED_GET_PRIORITY_MAX, sched_get_priority_max,   125)  /* (policy) */ \
    X(SCHED_GET_PRIORITY_MIN, sched_get_priority_min,   126)  /* (policy) */ \
    X(KILL,                   kill,                     129)  /* (pid, sig) */ \
    X(TKILL,                  tkill,                    130)  /* (tid, sig): the calling thread, or a process by its pid */ \
    X(TGKILL,                 tgkill,                   131)  /* (pid, tid, sig): as tkill */ \
    X(SIGALTSTACK,            sigaltstack,              132)  /* (const struct espix_sigstack *set, *old): the calling thread's */ \
    X(RT_SIGSUSPEND,          rt_sigsuspend,            133)  /* (const uint64_t *mask, 8): -EINTR once a handler is due */ \
    X(RT_SIGACTION,           rt_sigaction,             134)  /* (sig, const struct espix_sigaction *, old, 8) */ \
    X(RT_SIGPROCMASK,         rt_sigprocmask,           135)  /* (how, const uint64_t *set, uint64_t *old, 8): the thread's */ \
    X(RT_SIGPENDING,          rt_sigpending,            136)  /* (uint64_t *, 8): pending and blocked */ \
    X(RT_SIGQUEUEINFO,        rt_sigqueueinfo,          138)  /* (pid, sig, const siginfo_t *): si_code, below 0, and si_value; who sends it the kernel says */ \
    X(RT_SIGRETURN,           rt_sigreturn,             139)  /* (): what a handler's return does; its frame is at sp */ \
    X(SETGID,                 setgid,                   144)  /* (gid): root's to change; anyone may name their own */ \
    X(SETUID,                 setuid,                   146)  /* (uid): root's to change, for good; anyone may name their own */ \
    X(TIMES,                  times,                    153)  /* (uint32_t tms[4] or 0): ticks of 1/100 s since boot */ \
    X(SETPGID,                setpgid,                  154)  /* (pid, pgid) */ \
    X(GETPGID,                getpgid,                  155)  /* (pid) */ \
    X(GETSID,                 getsid,                   156)  /* (pid) */ \
    X(SETSID,                 setsid,                   157)  /* (): the new session's id */ \
    X(GETGROUPS,              getgroups,                158)  /* (size, uint32_t *list): the count; size 0 only counts */ \
    X(SETGROUPS,              setgroups,                159)  /* (size, const uint32_t *list): root only */ \
    X(UNAME,                  uname,                    160)  /* (struct espix_utsname *): Linux's struct new_utsname */ \
    X(UMASK,                  umask,                    166)  /* (mask): the old one */ \
    X(PRCTL,                  prctl,                    167)  /* (PR_SET_NAME or PR_GET_NAME, char[16]): the process's name, whichever thread asks */ \
    X(GETCPU,                 getcpu,                   168)  /* (uint32_t *cpu or 0, uint32_t *node or 0) */ \
    X(GETPID,                 getpid,                   172)  /* () */ \
    X(GETPPID,                getppid,                  173)  /* () */ \
    X(GETUID,                 getuid,                   174)  /* () */ \
    X(GETEUID,                geteuid,                  175)  /* () */ \
    X(GETGID,                 getgid,                   176)  /* () */ \
    X(GETEGID,                getegid,                  177)  /* () */ \
    X(GETTID,                 gettid,                   178)  /* () */ \
    X(SYSINFO,                sysinfo,                  179)  /* (struct espix_sysinfo *): the memory apps are given, in mem_unit bytes */ \
    X(SOCKET,                 socket,                   198)  /* (domain, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol) */ \
    X(SOCKETPAIR,             socketpair,               199)  /* (AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, int fds[2]) */ \
    X(BIND,                   bind,                     200)  /* (fd, addr, len) */ \
    X(LISTEN,                 listen,                   201)  /* (fd, backlog) */ \
    X(ACCEPT,                 accept,                   202)  /* (fd, addr or 0, socklen_t *len) */ \
    X(CONNECT,                connect,                  203)  /* (fd, addr, len) */ \
    X(GETSOCKNAME,            getsockname,              204)  /* (fd, addr, socklen_t *len) */ \
    X(GETPEERNAME,            getpeername,              205)  /* (fd, addr, socklen_t *len) */ \
    X(SENDTO,                 sendto,                   206)  /* (fd, buf, len, flags, to or 0, tolen) */ \
    X(RECVFROM,               recvfrom,                 207)  /* (fd, buf, len, flags, from or 0, socklen_t *fromlen) */ \
    X(SETSOCKOPT,             setsockopt,               208)  /* (fd, level, name, val, len) */ \
    X(GETSOCKOPT,             getsockopt,               209)  /* (fd, level, name, val, socklen_t *len) */ \
    X(SHUTDOWN,               shutdown,                 210)  /* (fd, how) */ \
    X(SENDMSG,                sendmsg,                  211)  /* (fd, const struct espix_msghdr *, flags) */ \
    X(RECVMSG,                recvmsg,                  212)  /* (fd, struct espix_msghdr *, flags) */ \
    X(BRK,                    brk,                      214)  /* (addr): the break, moved there if it could be */ \
    X(MUNMAP,                 munmap,                   215)  /* (addr, len) */ \
    X(CLONE,                  clone,                    220)  /* (flags, stack or 0, uint32_t *ptid, tls, uint32_t *ctid): fork, vfork or a thread; the child returns 0 */ \
    X(EXECVE,                 execve,                   221)  /* (path, argv, envp): returns only with an error */ \
    X(MMAP,                   mmap,                     222)  /* (addr, len, prot, flags, fd, offset in pages); Linux's mmap2 */ \
    X(MPROTECT,               mprotect,                 226)  /* (addr, len, prot) */ \
    X(MSYNC,                  msync,                    227)  /* (addr, len, flags) */ \
    X(MINCORE,                mincore,                  232)  /* (addr, len, uint8_t *vec): 1 a page resident */ \
    X(MADVISE,                madvise,                  233)  /* (addr, len, advice) */ \
    X(ACCEPT4,                accept4,                  242)  /* (fd, addr or 0, socklen_t *len, SOCK_* flags) */ \
    X(RISCV_FLUSH_ICACHE,     riscv_flush_icache,       259)  /* (start, end, flags): machine code written there can be run; a RISC-V app with an MMU only */ \
    X(PRLIMIT64,              prlimit64,                261)  /* (0 or the caller's pid, resource, const uint64_t[2] or 0, uint64_t[2] or 0): read; none can be raised or lowered yet */ \
    X(RENAMEAT2,              renameat2,                276)  /* (dirfd or AT_FDCWD, from, dirfd or AT_FDCWD, to, RENAME_NOREPLACE or 0) */ \
    X(GETRANDOM,              getrandom,                278)  /* (buf, len, flags) */ \
    X(MEMFD_CREATE,           memfd_create,             279)  /* (name, MFD_*): a file in memory without a name; it cannot be sealed */ \
    X(STATX,                  statx,                    291)  /* (dirfd or AT_FDCWD, path, flags, mask, struct espix_statx *): AT_EMPTY_PATH with an empty path for dirfd's file */ \
    X(CLOCK_GETTIME,          clock_gettime,            403)  /* (clock, struct espix_timespec *); Linux's clock_gettime64 */ \
    X(CLOCK_SETTIME,          clock_settime,            404)  /* (CLOCK_REALTIME, const struct espix_timespec *): root's; Linux's clock_settime64 */ \
    X(CLOCK_NANOSLEEP,        clock_nanosleep,          407)  /* (clock, TIMER_ABSTIME or 0, const struct espix_timespec *, rem or 0); Linux's clock_nanosleep_time64 */ \
    X(UTIMENSAT,              utimensat,                412)  /* (dirfd or AT_FDCWD, path or 0 for dirfd's file, const struct espix_timespec[2] or 0, flags); Linux's utimensat_time64 */ \
    X(PSELECT6,               pselect6,                 413)  /* (n, uint32_t *read, *write, *except, const struct espix_timespec * or 0, const uint32_t {mask, 8} * or 0); Linux's pselect6_time64 */ \
    X(PPOLL,                  ppoll,                    414)  /* (struct pollfd *, nfds, const struct espix_timespec * or 0, const uint64_t *mask or 0, 8); Linux's ppoll_time64 */ \
    X(RT_SIGTIMEDWAIT,        rt_sigtimedwait,          421)  /* (const uint64_t *set, siginfo_t * or 0, const struct espix_timespec * or 0, 8): the signal; Linux's rt_sigtimedwait_time64 */ \
    X(FUTEX,                  futex,                    422)  /* (uaddr, op, val, const struct espix_timespec *, uaddr2): wait, wake or requeue; Linux's futex_time64 */

/* espix's own, from ESPIX_SYS_OWN: what Linux has no call for, or does in libc. */
#define ESPIX_SYS_OWN 2048
#define ESPIX_SYSCALLS_OWN(X) \
    X(GETADDRINFO,            getaddrinfo,             2048)  /* (node, service, hints, out, max): a count, -errno, or -ESPIX_EAI_* */ \
    X(VFORK,                  vfork,                   2054)  /* (0 or a resume point): an app's without an MMU, around libespix's setjmp; with one, vfork is clone */ \
    X(GFX_OPEN,               gfx_open,                2055)  /* (full_w, full_h): the screen's handle; 0,0 keeps its size */ \
    X(GFX_WINDOW,             gfx_window,              2056)  /* (title or 0, w, h, flags): a handle, | ESPIX_SYS_GFX_WINDOWED for a window rather than the screen */ \
    X(GFX_CLOSE,              gfx_close,               2057)  /* (gfx) */ \
    X(GFX_SURFACE,            gfx_surface,             2058)  /* (w, h, struct espix_gfx_fb *, gfx): a handle; 0,0 is gfx's size */ \
    X(GFX_SURFACE_FMT,        gfx_surface_fmt,         2059)  /* (w, h, fb, gfx, espix_fmt_t): gfx_surface in a format, or -EINVAL */ \
    X(GFX_FREE,               gfx_free,                2060)  /* (handle): its pixels are unmapped */ \
    X(GFX_PRESENT,            gfx_present,             2061)  /* (gfx, surface, x, y, w, h): w 0 scales it to fill the screen */ \
    X(GFX_ATTACH,             gfx_attach,              2062)  /* (gfx, surface, x, y, w, h): the window shows the surface; w 0 for all of it */ \
    X(GFX_HINTS,              gfx_hints,               2064)  /* (gfx, min_w, min_h, max_w, max_h): the window's size limits, 0 for none */ \
    X(AUDIO_OPEN,             audio_open,              2065)  /* (const struct espix_audio_fmt *): a handle */ \
    X(AUDIO_WRITE,            audio_write,             2066)  /* (handle, buf, len): bytes taken, blocking while the ring is full */ \
    X(AUDIO_CTL,              audio_ctl,               2067)  /* (handle, ESPIX_AUDIO_*, arg) */ \
    X(AUDIO_CLOSE,            audio_close,             2068)  /* (handle): what is queued plays out */ \
    X(GFX_EVENTS,             gfx_events,              2069)  /* (gfx): a descriptor to poll and read struct espix_input from; it closes with gfx */ \
    X(GFX_DRAW,               gfx_draw,                2070)  /* (surface, const struct espix_gfx_op *, n): how many of them the drawing hardware did, from the first on */

#define ESPIX_SYSCALLS(X) ESPIX_SYSCALLS_LINUX(X) ESPIX_SYSCALLS_OWN(X)

/* The longest path a syscall takes, with its NUL: the kernel's ESPIX_PATH_MAX. */
#define ESPIX_SYS_PATH_MAX 128

/* The clock /proc counts in, and sysconf(_SC_CLK_TCK): Linux's USER_HZ, whatever the kernel's tick. */
#define ESPIX_USER_HZ 100

/* The app ABI an app is built for, in its .note.espix (tools/build-libc.sh); another is refused at exec. */
#define ESPIX_ABI_VERSION 5

/*
 * A U-mode process starts as on Linux: sp at argc, then argv, envp and the auxv. espix adds one
 * auxv entry, ESPIX_AT_DL: the objects it was loaded with, the executable first, then each library
 * in load order, and the static TLS block over all of them.
 */
#define ESPIX_AT_DL 0x45530001u

struct espix_dl_obj {
    uint32_t base;          /* added to the object's own addresses: 0 for an executable */
    uint32_t phdr;          /* its program headers, copied onto the stack */
    uint32_t phnum;
    uint32_t name;          /* its path */
    uint32_t dynamic;       /* its PT_DYNAMIC in memory, or 0 */
    uint32_t tls_offset;    /* its TLS from tp, when it has PT_TLS */
};

struct espix_dl {
    uint32_t nobj;
    uint32_t tls_size, tls_align;
    struct espix_dl_obj obj[];
};

/* GFX_WINDOW's result for a window: the desktop's, not the screen. */
#define ESPIX_SYS_GFX_WINDOWED 0x100

/* SCHED_RR's and SCHED_FIFO's priorities, the band CONFIG_ESPIX_PROC_PRIORITY is chosen from; above that is root's. */
#define ESPIX_THREAD_PRIO_MIN 1
#define ESPIX_THREAD_PRIO_MAX 10
enum {
#define ESPIX_SYS_ENUM_(name, lname, nr) ESPIX_SYS_##name = nr,
    ESPIX_SYSCALLS(ESPIX_SYS_ENUM_)
#undef ESPIX_SYS_ENUM_
};

/* prctl's options. */
#define ESPIX_PR_SET_NAME 15
#define ESPIX_PR_GET_NAME 16

/* uname's fields: Linux's struct new_utsname. */
#define ESPIX_UTS_LEN 65
struct espix_utsname {
    char sysname[ESPIX_UTS_LEN];
    char nodename[ESPIX_UTS_LEN];
    char release[ESPIX_UTS_LEN];
    char version[ESPIX_UTS_LEN];
    char machine[ESPIX_UTS_LEN];
    char domainname[ESPIX_UTS_LEN];
};

/* With an MMU the heap ends below this, and every mapping is above. */
#define ESPIX_BRK_MAX 0x20000000u

/* mmap's protections and flags, and madvise's advice: Linux's (user/include/sys/mman.h). */
#define ESPIX_PROT_READ           0x1
#define ESPIX_PROT_WRITE          0x2
#define ESPIX_PROT_EXEC           0x4
#define ESPIX_MAP_SHARED          0x01
#define ESPIX_MAP_PRIVATE         0x02
#define ESPIX_MAP_SHARED_VALIDATE 0x03
#define ESPIX_MAP_TYPE            0x0f
#define ESPIX_MAP_FIXED           0x10
#define ESPIX_MAP_ANONYMOUS       0x20
#define ESPIX_MAP_POPULATE        0x8000
#define ESPIX_MAP_FIXED_NOREPLACE 0x100000
#define ESPIX_MADV_DONTNEED       4
#define ESPIX_MADV_FREE           8

/* A process's descriptors: sysconf(_SC_OPEN_MAX). */
#define ESPIX_OPEN_MAX 32

/* A process's supplementary groups: sysconf(_SC_NGROUPS_MAX), and setgroups' limit. */
#define ESPIX_SYS_NGROUPS_MAX 8

/* A terminal's ioctls on fds 0-2, carrying a struct espix_termios. */
#define ESPIX_TCGETS     0x5401
#define ESPIX_TCSETS     0x5402      /* +1 TCSADRAIN, +2 TCSAFLUSH */
#define ESPIX_TCSBRK     0x5409      /* tcdrain's; nothing to wait for, as TCXONC has nothing to hold */
#define ESPIX_TCXONC     0x540A
#define ESPIX_TCFLSH     0x540B
#define ESPIX_TIOCGPGRP  0x540F
#define ESPIX_TIOCSPGRP  0x5410
#define ESPIX_TIOCGWINSZ 0x5413
#define ESPIX_TIOCSWINSZ 0x5414
#define ESPIX_FIONREAD   0x541B
#define ESPIX_FIONBIO    0x5421

/* An interface's, on any socket: struct espix_ifreq, and for the first struct espix_ifconf. */
#define ESPIX_SIOCGIFNAME    0x8910
#define ESPIX_SIOCGIFCONF    0x8912
#define ESPIX_SIOCGIFFLAGS   0x8913
#define ESPIX_SIOCGIFADDR    0x8915
#define ESPIX_SIOCGIFDSTADDR 0x8917
#define ESPIX_SIOCGIFBRDADDR 0x8919
#define ESPIX_SIOCGIFNETMASK 0x891b
#define ESPIX_SIOCGIFMETRIC  0x891d
#define ESPIX_SIOCGIFMTU     0x8921
#define ESPIX_SIOCGIFHWADDR  0x8927
#define ESPIX_SIOCGIFINDEX   0x8933
#define ESPIX_SIOCGIFTXQLEN  0x8942
#define ESPIX_SIOCGIFMAP     0x8970
/* And of root's, to set it: a program's own interface (/dev/net/tun) takes these. */
#define ESPIX_SIOCSIFFLAGS   0x8914
#define ESPIX_SIOCSIFADDR    0x8916
#define ESPIX_SIOCSIFDSTADDR 0x8918
#define ESPIX_SIOCSIFBRDADDR 0x891a
#define ESPIX_SIOCSIFNETMASK 0x891c
#define ESPIX_SIOCSIFMETRIC  0x891e
#define ESPIX_SIOCSIFMTU     0x8922
#define ESPIX_SIOCSIFHWADDR  0x8924
#define ESPIX_SIOCSIFTXQLEN  0x8943

static inline bool espix_ifreq_sets(uint32_t req)
{
    return req == ESPIX_SIOCSIFFLAGS || req == ESPIX_SIOCSIFADDR || req == ESPIX_SIOCSIFDSTADDR ||
           req == ESPIX_SIOCSIFBRDADDR || req == ESPIX_SIOCSIFNETMASK || req == ESPIX_SIOCSIFMETRIC ||
           req == ESPIX_SIOCSIFMTU || req == ESPIX_SIOCSIFHWADDR || req == ESPIX_SIOCSIFTXQLEN;
}

/* /dev/net/tun's: struct espix_ifreq with flags, or a number for the first. */
#define ESPIX_TUNGETFEATURES 0x800454cf
#define ESPIX_TUNSETIFF      0x400454ca
#define ESPIX_TUNGETIFF      0x800454d2
#define ESPIX_IFF_TUN        0x0001
#define ESPIX_IFF_NO_PI      0x1000

struct espix_ifreq {
    char    name[16];
    uint8_t data[16];           /* a number, or a sockaddr */
};

struct espix_ifconf {
    int32_t  len;               /* bytes, there and back */
    uint32_t req;               /* struct espix_ifreq *, or 0 to ask how many bytes */
};

struct espix_sockaddr_in {
    uint16_t family, port;
    uint32_t addr;
    uint8_t  zero[8];
};

#define ESPIX_NCCS 19
struct espix_termios {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t  line, cc[ESPIX_NCCS];
};

/* A thread's robust locks, in user memory: each entry points at the next, the last at the head, and its lock's word is
 * `offset` from it, with the owner's tid in its low 30 bits. At the thread's end the kernel marks those it still has. */
struct espix_robust_list {
    uint32_t next;
    int32_t  offset;
    uint32_t pending;           /* one being locked or unlocked */
};
#define ESPIX_FUTEX_WAITERS    0x80000000u
#define ESPIX_FUTEX_OWNER_DIED 0x40000000u

/*
 * FUTEX ops: wait while *uaddr == val (a relative timeout, or none), or wake up to val waiters. In memory that a mapping
 * shares the waiters may be another process's, unless both sides say PRIVATE.
 */
#define ESPIX_FUTEX_WAIT       0
#define ESPIX_FUTEX_WAKE       1
#define ESPIX_FUTEX_REQUEUE    3
#define ESPIX_FUTEX_WAIT_OWNER 64   /* espix's own: wait too while the thread whose id is in the top bits of val runs, else -ESRCH */
#define ESPIX_FUTEX_PRIVATE    128
#define ESPIX_FUTEX_OWNER_SHIFT 12

/* CLONE's flags: SIGCHLD alone is fork, with VM and VFORK vfork, and the THREAD set a thread. */
#define ESPIX_CLONE_VM             0x00000100
#define ESPIX_CLONE_FS             0x00000200
#define ESPIX_CLONE_FILES          0x00000400
#define ESPIX_CLONE_SIGHAND        0x00000800
#define ESPIX_CLONE_VFORK          0x00004000
#define ESPIX_CLONE_THREAD         0x00010000
#define ESPIX_CLONE_SYSVSEM        0x00040000
#define ESPIX_CLONE_SETTLS         0x00080000
#define ESPIX_CLONE_PARENT_SETTID  0x00100000
#define ESPIX_CLONE_CHILD_CLEARTID 0x00200000
#define ESPIX_CLONE_DETACHED       0x00400000
#define ESPIX_CLONE_CHILD_SETTID   0x01000000

struct espix_statx_time {
    int64_t  sec;
    uint32_t nsec;
    int32_t  pad;
};

struct espix_statx {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t nlink, uid, gid;
    uint16_t mode, pad0;
    uint64_t ino, size, blocks, attributes_mask;
    struct espix_statx_time atime, btime, ctime, mtime;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t mnt_id;
    uint32_t dio_mem_align, dio_offset_align;
    uint64_t pad3[12];
};

struct espix_timespec {
    int64_t sec;
    int32_t nsec;
    int32_t pad;
};

/* UTIMENSAT's nsec, Linux's values. */
#define ESPIX_UTIME_NOW  0x3fffffff
#define ESPIX_UTIME_OMIT 0x3ffffffe

/* Linux's old 32-bit timevals, which its rv32 interval timers still take. */
struct espix_itimerval {
    struct {
        int32_t sec, usec;
    } interval, value;
};

/* fcntl()'s lock, Linux's struct flock64. */
struct espix_flock {
    int16_t type, whence;
    int32_t pad;
    int64_t start, len;
    int32_t pid, pad2;
};

struct espix_iovec {
    uint32_t base, len;
};

/* Who is at the other end of a Unix socket: SO_PEERCRED's answer, and SCM_CREDENTIALS'. */
struct espix_ucred {
    int32_t  pid;
    uint32_t uid, gid;
};

/* One of a message's control records: its data follows, and the next at a multiple of 4. */
struct espix_cmsghdr {
    uint32_t len;
    int32_t  level, type;
};

struct espix_msghdr {
    uint32_t name, namelen, iov, iovlen, control, controllen, flags;
};

struct espix_statfs {
    uint32_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    int32_t  fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
};

/* SA_* flags; the handler is SIG_DFL (0), SIG_IGN (1) or a function. A mask's bit is the signal less one. */
struct espix_sigaction {
    uint32_t handler, flags;
    uint64_t mask;
};

struct espix_siginfo {
    int32_t signo, err, code;
    union {
        struct {
            int32_t  pid;
            uint32_t uid;
            int32_t  status;    /* SIGCHLD's: the exit status, or the signal */
        };
        uint32_t addr;          /* a fault's */
        uint32_t pad[29];
    };
};

/* stack_t: where a thread's SA_ONSTACK handlers run. */
struct espix_sigstack {
    uint32_t sp, flags, size;
};
#define ESPIX_SS_ONSTACK 1u
#define ESPIX_SS_DISABLE 2u
#define ESPIX_SS_MIN     2048u

/* What a handler finds at sp, and its return puts back: struct rt_sigframe. */
struct espix_ucontext {
    uint32_t flags, link;
    struct espix_sigstack stack;
    uint64_t mask __attribute__((packed, aligned(4)));  /* the thread's before the handler */
    uint8_t  pad[120];
    uint32_t regs[32] __attribute__((aligned(16)));     /* pc, then x1-x31 */
    uint32_t fregs[33];         /* f0-f31, fcsr */
    uint32_t fpad[99];          /* the room Linux keeps for a wider FPU's */
};

struct espix_sigframe {
    struct espix_siginfo  info;
    struct espix_ucontext uc;
};

/* One getdents64 record; the next starts reclen bytes on, 8-aligned. */
struct espix_dirent {
    uint64_t ino;
    int64_t  off;
    uint16_t reclen;
    uint8_t  type;
    char     name[];
};

struct espix_sysinfo {
    int32_t  uptime;
    uint32_t loads[3];
    uint32_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t totalhigh, freehigh, mem_unit;
    uint8_t  pad2[8];
};

/* GETADDRINFO's failures, past every errno: Linux's resolver codes, which are libc's, are -(n - 200). */
#define ESPIX_EAI(n) (200 + (n))

/* One getaddrinfo() result, and its hints: addr holds addrlen bytes of a sockaddr. */
struct espix_addrinfo {
    int32_t  flags, family, socktype, protocol;
    uint32_t addrlen;
    uint8_t  addr[28];
};

/* A surface's pixels, mapped into the app: stride is in pixels. */
struct espix_gfx_fb {
    int32_t  w, h, stride;
    uint32_t pixels;
};

/* An espix_draw_t for the kernel: its source by its handle, -1 for none. A rectangle is x, y, w, h. */
struct espix_gfx_op {
    uint8_t  op, alpha, flags, zero;
    uint32_t color;
    int32_t  src;
    int16_t  to[4], from[4];
};

/* The most of them in one call. */
#define ESPIX_GFX_OPS 64

/* espix_input_event_t, fixed-width. */
struct espix_input {
    uint32_t kind;
    int16_t  x, y;
    uint32_t buttons, keysym, down;
};

struct espix_audio_fmt {
    uint32_t rate, channels, bits;
};

/* AUDIO_CTL ops: a volume of 0-100, mute on or off, or the microseconds queued. */
#define ESPIX_AUDIO_VOLUME 0
#define ESPIX_AUDIO_MUTE   1
#define ESPIX_AUDIO_QUEUED 2
