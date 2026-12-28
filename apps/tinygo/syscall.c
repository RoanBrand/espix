/*
 * Go's system calls for espix. TinyGo has no 32-bit RISC-V Linux, and compiles for one as linux/arm; its syscall
 * package therefore asks with ARM's numbers, flags and structures, and this answers with espix's libc.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The same arguments on both: ARM's number, then Linux's generic one. */
static const uint16_t k_same[][2] = {
    { 1, SYS_exit }, { 3, SYS_read }, { 4, SYS_write }, { 6, SYS_close }, { 11, SYS_execve }, { 12, SYS_chdir },
    { 20, SYS_getpid }, { 21, SYS_mount }, { 36, SYS_sync }, { 37, SYS_kill }, { 41, SYS_dup }, { 43, SYS_times },
    { 52, SYS_umount2 }, { 54, SYS_ioctl }, { 57, SYS_setpgid }, { 60, SYS_umask }, { 64, SYS_getppid },
    { 66, SYS_setsid }, { 91, SYS_munmap }, { 94, SYS_fchmod }, { 116, SYS_sysinfo }, { 118, SYS_fsync }, { 133, SYS_fchdir },
    { 122, SYS_uname }, { 125, SYS_mprotect }, { 132, SYS_getpgid }, { 143, SYS_flock }, { 144, SYS_msync },
    { 145, SYS_readv }, { 146, SYS_writev }, { 147, SYS_getsid }, { 148, SYS_fsync }, { 158, SYS_sched_yield },
    { 172, SYS_prctl }, { 183, SYS_getcwd }, { 184, SYS_capget }, { 192, SYS_mmap2 }, { 199, SYS_getuid },
    { 200, SYS_getgid }, { 201, SYS_geteuid }, { 202, SYS_getegid }, { 205, SYS_getgroups }, { 206, SYS_setgroups },
    { 207, SYS_fchown }, { 213, SYS_setuid }, { 214, SYS_setgid }, { 217, SYS_getdents64 }, { 220, SYS_madvise },
    { 224, SYS_gettid }, { 248, SYS_exit_group }, { 266, SYS_statfs64 }, { 267, SYS_fstatfs64 }, { 268, SYS_tgkill },
    { 280, SYS_waitid }, { 281, SYS_socket }, { 282, SYS_bind }, { 283, SYS_connect }, { 284, SYS_listen },
    { 286, SYS_getsockname }, { 287, SYS_getpeername }, { 288, SYS_socketpair }, { 290, SYS_sendto },
    { 292, SYS_recvfrom }, { 293, SYS_shutdown }, { 295, SYS_getsockopt },
    { 296, SYS_sendmsg }, { 297, SYS_recvmsg }, { 323, SYS_mkdirat }, { 324, SYS_mknodat }, { 325, SYS_fchownat },
    { 328, SYS_unlinkat }, { 330, SYS_linkat }, { 331, SYS_symlinkat }, { 332, SYS_readlinkat }, { 333, SYS_fchmodat },
    { 334, SYS_faccessat }, { 358, SYS_dup3 }, { 359, SYS_pipe2 }, { 366, SYS_accept4 }, { 369, SYS_prlimit64 },
    { 382, SYS_renameat2 }, { 384, SYS_getrandom }, { 385, SYS_memfd_create },
};

struct arm_time { int32_t sec, frac; };

struct arm_stat {
    uint64_t dev;
    uint32_t pad1, ino32, mode, nlink, uid, gid;
    uint64_t rdev, pad2;
    int64_t  size;
    int32_t  blksize, pad3;
    int64_t  blocks;
    struct arm_time atim, mtim, ctim;
    uint64_t ino;
};

static struct arm_time arm_time(struct timespec t) { return (struct arm_time){ (int32_t)t.tv_sec, (int32_t)t.tv_nsec }; }

static int stat_out(int r, const struct stat *st, struct arm_stat *out)
{
    if (r == 0) {
        *out = (struct arm_stat){
            .dev = st->st_dev, .ino32 = (uint32_t)st->st_ino, .mode = st->st_mode, .nlink = st->st_nlink,
            .uid = st->st_uid, .gid = st->st_gid, .rdev = st->st_rdev, .size = st->st_size,
            .blksize = st->st_blksize, .blocks = st->st_blocks, .atim = arm_time(st->st_atim),
            .mtim = arm_time(st->st_mtim), .ctim = arm_time(st->st_ctim), .ino = st->st_ino,
        };
    }
    return r;
}

/* The four open flags whose bits ARM has elsewhere. */
static const int k_oflag[][2] = {
    { 0x4000, O_DIRECTORY }, { 0x8000, O_NOFOLLOW }, { 0x10000, O_DIRECT }, { 0x20000, 0 /* O_LARGEFILE: always */ },
};

static int oflags(int f, int from, int to)
{
    int r = f;
    for (unsigned i = 0; i < sizeof(k_oflag) / sizeof(k_oflag[0]); i++) {
        r &= ~k_oflag[i][from];
    }
    for (unsigned i = 0; i < sizeof(k_oflag) / sizeof(k_oflag[0]); i++) {
        r |= (f & k_oflag[i][from]) ? k_oflag[i][to] : 0;
    }
    return r;
}

static const struct timespec *times_in(const struct arm_time *t, int unit, struct timespec out[2])
{
    for (int i = 0; t != NULL && i < 2; i++) {
        out[i] = (struct timespec){ .tv_sec = t[i].sec, .tv_nsec = t[i].frac * unit };
    }
    return (t != NULL) ? out : NULL;
}

static int64_t wide(uint32_t lo, uint32_t hi) { return (int64_t)((uint64_t)hi << 32 | lo); }

static long call(long nr, long a, long b, long c, long d, long e, long f)
{
    struct stat st;
    struct timespec ts[2];
    switch (nr) {
    case 63:  return dup2(a, b);
    case 78: {
        struct timeval tv;
        const int r = gettimeofday(&tv, NULL);
        *(struct arm_time *)a = (struct arm_time){ (int32_t)tv.tv_sec, (int32_t)tv.tv_usec };
        return r;
    }
    case 114: return waitpid(a, (int *)b, c);
    case 142: {
        struct timeval tv;
        const struct arm_time *const t = (const struct arm_time *)e;
        if (t != NULL) {
            tv = (struct timeval){ .tv_sec = t->sec, .tv_usec = t->frac };
        }
        return select(a, (fd_set *)b, (fd_set *)c, (fd_set *)d, (t != NULL) ? &tv : NULL);
    }
    case 162: return nanosleep(times_in((const struct arm_time *)a, 1, ts), NULL);
    case 180: return pread(a, (void *)b, c, wide(e, f));
    case 181: return pwrite(a, (const void *)b, c, wide(e, f));
    case 193: return truncate((const char *)a, wide(c, d));
    case 194: return ftruncate(a, wide(c, d));
    case 197: return stat_out(fstat(a, &st), &st, (struct arm_stat *)b);
    case 55:
    case 221:
        if (b == F_SETFL) {
            return fcntl(a, b, oflags(c, 0, 1));
        }
        return (b == F_GETFL) ? oflags(fcntl(a, b), 1, 0) : fcntl(a, b, c);
    case 269: return utimensat(AT_FDCWD, (const char *)a, times_in((const struct arm_time *)b, 1000, ts), 0);
    case 294:
        /* The timeouts, with 32-bit times. */
        if (b == SOL_SOCKET && (c == 20 || c == 21)) {
            const struct arm_time *const t = (const struct arm_time *)d;
            const struct timeval tv = { .tv_sec = t->sec, .tv_usec = t->frac };
            return setsockopt(a, b, (c == 20) ? SO_RCVTIMEO : SO_SNDTIMEO, &tv, sizeof(tv));
        }
        return setsockopt(a, b, c, (const void *)d, e);
    case 322: return openat(a, (const char *)b, oflags(c, 0, 1), d);
    case 326: return utimensat(a, (const char *)b, times_in((const struct arm_time *)c, 1000, ts), 0);
    case 327: return stat_out(fstatat(a, (const char *)b, &st, d), &st, (struct arm_stat *)c);
    case 329: return renameat2(a, (const char *)b, c, (const char *)d, 0);
    case 348: return utimensat(a, (const char *)b, times_in((const struct arm_time *)c, 1, ts), d);
    default:
        for (unsigned i = 0; i < sizeof(k_same) / sizeof(k_same[0]); i++) {
            if (k_same[i][0] == nr) {
                return syscall(k_same[i][1], a, b, c, d, e, f);
            }
        }
        errno = ENOSYS;
        return -1;
    }
}

/* As the kernel answers: the result, or -errno. */
long espix_go_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
    const long r = call(nr, a, b, c, d, e, f);
    return (r == -1) ? -errno : r;
}

/* syscall.seek(): the whole of the new offset, or -errno. */
int64_t espix_go_seek(int fd, int64_t off, int whence)
{
    const off_t r = lseek(fd, off, whence);
    return (r == -1) ? -errno : r;
}

/* Linux's name for where errno is. */
int *__errno_location(void) { return &errno; }

/* The runtime's clock: 64-bit seconds and nanoseconds. */
int __clock_gettime64(int clk, int64_t out[2])
{
    struct timespec ts;
    const int r = clock_gettime((clk == 4 /* CLOCK_MONOTONIC_RAW */) ? CLOCK_MONOTONIC : clk, &ts);
    out[0] = ts.tv_sec;
    out[1] = ts.tv_nsec;
    return r;
}

/* The most a program's heap grows to: half of the memory there is, so that other programs still start. */
uintptr_t espix_go_heap_max(void)
{
    return (uintptr_t)sysconf(_SC_PHYS_PAGES) / 2 * (uintptr_t)sysconf(_SC_PAGESIZE);
}

/* A millisecond, for a goroutine that waits for a thread. */
void espix_go_pause(void)
{
    usleep(1000);
}
