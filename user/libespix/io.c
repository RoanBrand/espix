/* POSIX file calls as espix syscalls. off_t is 64 bits here (cmake/offt64.h). */
#define _GNU_SOURCE     /* AT_EMPTY_PATH */
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <time.h>
#include <sys/uio.h>
#include <unistd.h>
#include <utime.h>

#include "sys.h"

ssize_t read(int fd, void *buf, size_t n)
{
    return espix_ret(espix_sys3(ESPIX_SYS_READ, fd, buf, n));
}

ssize_t write(int fd, const void *buf, size_t n)
{
    return espix_ret(espix_sys3(ESPIX_SYS_WRITE, fd, buf, n));
}

ssize_t readv(int fd, const struct iovec *iov, int count)
{
    return (ssize_t)espix_ret(espix_sys3(ESPIX_SYS_READV, fd, iov, count));
}

ssize_t writev(int fd, const struct iovec *iov, int count)
{
    return (ssize_t)espix_ret(espix_sys3(ESPIX_SYS_WRITEV, fd, iov, count));
}

ssize_t pread(int fd, void *buf, size_t n, off_t off)
{
    return espix_ret(espix_sys5(ESPIX_SYS_PREAD, fd, buf, n, (uint32_t)off, (uint32_t)((uint64_t)off >> 32)));
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t off)
{
    return espix_ret(espix_sys5(ESPIX_SYS_PWRITE, fd, buf, n, (uint32_t)off, (uint32_t)((uint64_t)off >> 32)));
}

int openat(int dirfd, const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return espix_ret(espix_sys4(ESPIX_SYS_OPENAT, dirfd, path, flags, mode));
}

int open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return espix_ret(espix_sys4(ESPIX_SYS_OPENAT, AT_FDCWD, path, flags, mode));
}

int creat(const char *path, mode_t mode)
{
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int close(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_CLOSE, fd));
}

/* Named lseek64 by offt64.h's asm label. */
off_t lseek(int fd, off_t off, int whence)
{
    uint64_t pos = 0;
    const long r = espix_sys5(ESPIX_SYS_LLSEEK, fd, (uint32_t)((uint64_t)off >> 32), (uint32_t)off, &pos, whence);
    return (r < 0) ? espix_ret(r) : (off_t)pos;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
    struct espix_statx x;
    const long r = espix_sys5(ESPIX_SYS_STATX, dirfd, path, flags, 0x7ff, &x);
    if (r < 0) {
        return espix_ret(r);
    }
    *st = (struct stat){
        .st_dev = makedev(x.dev_major, x.dev_minor), .st_ino = x.ino, .st_ino16 = (unsigned short)x.ino, .st_mode = x.mode,
        .st_nlink = (nlink_t)x.nlink, .st_uid = (uid_t)x.uid, .st_gid = (gid_t)x.gid,
        .st_rdev = makedev(x.rdev_major, x.rdev_minor), .st_size = (off_t)x.size,
        .st_blksize = (blksize_t)x.blksize, .st_blocks = (blkcnt_t)x.blocks,
    };
    st->st_atime = (time_t)x.atime.sec;
    st->st_mtime = (time_t)x.mtime.sec;
    st->st_ctime = (time_t)x.ctime.sec;
    return 0;
}

int fstat(int fd, struct stat *st)
{
    return fstatat(fd, "", st, AT_EMPTY_PATH);
}

int stat(const char *path, struct stat *st)
{
    return fstatat(AT_FDCWD, path, st, 0);
}

int lstat(const char *path, struct stat *st)
{
    return fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t len)
{
    const long r = espix_sys4(ESPIX_SYS_READLINKAT, dirfd, path, buf, len);
    return (r < 0) ? espix_ret(r) : (ssize_t)r;
}

ssize_t readlink(const char *path, char *buf, size_t len)
{
    return readlinkat(AT_FDCWD, path, buf, len);
}

int unlinkat(int dirfd, const char *path, int flags)
{
    return espix_ret(espix_sys3(ESPIX_SYS_UNLINKAT, dirfd, path, flags));
}

int renameat2(int fromfd, const char *from, int tofd, const char *to, unsigned flags)
{
    return espix_ret(espix_sys5(ESPIX_SYS_RENAMEAT2, fromfd, from, tofd, to, flags));
}

int renameat(int fromfd, const char *from, int tofd, const char *to)
{
    return renameat2(fromfd, from, tofd, to, 0);
}

int mkdirat(int dirfd, const char *path, mode_t mode)
{
    return espix_ret(espix_sys3(ESPIX_SYS_MKDIRAT, dirfd, path, mode));
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev)
{
    return espix_ret(espix_sys4(ESPIX_SYS_MKNODAT, dirfd, path, mode, dev));
}

int mknod(const char *path, mode_t mode, dev_t dev)     { return mknodat(AT_FDCWD, path, mode, dev); }
int mkfifoat(int dirfd, const char *path, mode_t mode)  { return mknodat(dirfd, path, S_IFIFO | (mode & ~S_IFMT), 0); }
int mkfifo(const char *path, mode_t mode)               { return mkfifoat(AT_FDCWD, path, mode); }

int mount(const char *source, const char *target, const char *type, unsigned long flags, const void *data)
{
    return espix_ret(espix_sys5(ESPIX_SYS_MOUNT, source, target, type, flags, data));
}

int umount2(const char *target, int flags)    { return espix_ret(espix_sys2(ESPIX_SYS_UMOUNT2, target, flags)); }
int umount(const char *target)                { return umount2(target, 0); }

int unlink(const char *path)                  { return unlinkat(AT_FDCWD, path, 0); }
int rmdir(const char *path)                   { return unlinkat(AT_FDCWD, path, AT_REMOVEDIR); }
int rename(const char *from, const char *to)  { return renameat(AT_FDCWD, from, AT_FDCWD, to); }
int mkdir(const char *path, mode_t mode)      { return mkdirat(AT_FDCWD, path, mode); }

int truncate(const char *path, off_t len)
{
    return espix_ret(espix_sys3(ESPIX_SYS_TRUNCATE, path, (uint32_t)len, (uint32_t)((uint64_t)len >> 32)));
}

int ftruncate(int fd, off_t len)
{
    return espix_ret(espix_sys3(ESPIX_SYS_FTRUNCATE, fd, (uint32_t)len, (uint32_t)((uint64_t)len >> 32)));
}

int fsync(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_FSYNC, fd));
}

int dup(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_DUP, fd));
}

int dup3(int fd, int newfd, int flags)
{
    return espix_ret(espix_sys3(ESPIX_SYS_DUP3, fd, newfd, flags));
}

int dup2(int fd, int newfd)
{
    if (fd == newfd) {
        return (fcntl(fd, F_GETFD) < 0) ? -1 : newfd;
    }
    return dup3(fd, newfd, 0);
}

int fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return espix_ret(espix_sys3(ESPIX_SYS_FCNTL, fd, cmd, arg));
}

int flock(int fd, int op)
{
    return espix_ret(espix_sys2(ESPIX_SYS_FLOCK, fd, op));
}

int lockf(int fd, int op, off_t size)
{
    const short type = (op == F_ULOCK) ? F_UNLCK : (op == F_TEST) ? F_RDLCK : F_WRLCK;
    struct flock l = { .l_type = type, .l_whence = SEEK_CUR, .l_len = size };
    switch (op) {
    case F_ULOCK:
    case F_TLOCK:
        return fcntl(fd, F_SETLK, &l);
    case F_LOCK:
        return fcntl(fd, F_SETLKW, &l);
    case F_TEST:
        if (fcntl(fd, F_GETLK, &l) != 0) {
            return -1;
        }
        if (l.l_type == F_UNLCK) {
            return 0;
        }
        errno = EACCES;
        return -1;
    default:
        errno = EINVAL;
        return -1;
    }
}

int isatty(int fd)
{
    struct winsize ws;
    return ioctl(fd, TIOCGWINSZ, &ws) == 0;
}

/* The effective ids are the real ones, so AT_EACCESS changes nothing. */
int faccessat(int dirfd, const char *path, int how, int flags)
{
    if (flags & ~AT_EACCESS) {
        errno = EINVAL;
        return -1;
    }
    return espix_ret(espix_sys3(ESPIX_SYS_FACCESSAT, dirfd, path, how));
}

int access(const char *path, int how)
{
    return faccessat(AT_FDCWD, path, how, 0);
}

static int set_times(int dirfd, const char *path, const struct timespec ts[2], int flags)
{
    struct espix_timespec k[2];
    for (int i = 0; ts != NULL && i < 2; i++) {
        k[i] = (struct espix_timespec){
            .sec  = ts[i].tv_sec,
            .nsec = (ts[i].tv_nsec == UTIME_NOW) ? ESPIX_UTIME_NOW : (ts[i].tv_nsec == UTIME_OMIT) ? ESPIX_UTIME_OMIT : ts[i].tv_nsec,
        };
    }
    return espix_ret(espix_sys4(ESPIX_SYS_UTIMENSAT, dirfd, path, ts != NULL ? k : NULL, flags));
}

int utimensat(int dirfd, const char *path, const struct timespec ts[2], int flags)
{
    return set_times(dirfd, path, ts, flags);
}

int futimens(int fd, const struct timespec ts[2])
{
    return set_times(fd, NULL, ts, 0);
}

int utime(const char *path, const struct utimbuf *times)
{
    if (times == NULL) {
        return set_times(AT_FDCWD, path, NULL, 0);
    }
    const struct timespec ts[2] = { { .tv_sec = times->actime }, { .tv_sec = times->modtime } };
    return set_times(AT_FDCWD, path, ts, 0);
}

int utimes(const char *path, const struct timeval tv[2])
{
    if (tv == NULL) {
        return set_times(AT_FDCWD, path, NULL, 0);
    }
    const struct timespec ts[2] = { { tv[0].tv_sec, tv[0].tv_usec * 1000 }, { tv[1].tv_sec, tv[1].tv_usec * 1000 } };
    return set_times(AT_FDCWD, path, ts, 0);
}

int lutimes(const char *path, const struct timeval tv[2])
{
    if (tv == NULL) {
        return set_times(AT_FDCWD, path, NULL, AT_SYMLINK_NOFOLLOW);
    }
    const struct timespec ts[2] = { { tv[0].tv_sec, tv[0].tv_usec * 1000 }, { tv[1].tv_sec, tv[1].tv_usec * 1000 } };
    return set_times(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

int fchmod(int fd, mode_t mode)
{
    return espix_ret(espix_sys2(ESPIX_SYS_FCHMOD, fd, mode));
}

int fchown(int fd, uid_t uid, gid_t gid)
{
    return espix_ret(espix_sys3(ESPIX_SYS_FCHOWN, fd, (long)uid, (long)gid));
}

int fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags)
{
    return espix_ret(espix_sys5(ESPIX_SYS_FCHOWNAT, dirfd, path, (long)uid, (long)gid, flags));
}

int chown(const char *path, uid_t uid, gid_t gid)  { return fchownat(AT_FDCWD, path, uid, gid, 0); }
int lchown(const char *path, uid_t uid, gid_t gid) { return fchownat(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW); }

int linkat(int fromfd, const char *from, int tofd, const char *to, int flags)
{
    return espix_ret(espix_sys5(ESPIX_SYS_LINKAT, fromfd, from, tofd, to, flags));
}

int link(const char *from, const char *to)
{
    return linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}

int symlinkat(const char *target, int dirfd, const char *path)
{
    return espix_ret(espix_sys3(ESPIX_SYS_SYMLINKAT, target, dirfd, path));
}

int symlink(const char *target, const char *path)
{
    return symlinkat(target, AT_FDCWD, path);
}

void sync(void)
{
    (void)espix_sys0(ESPIX_SYS_SYNC);
}

char *mkdtemp(char *tmpl)
{
    const size_t n = strlen(tmpl);
    if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }
    static const char set[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int tries = 0; tries < 100; tries++) {
        uint8_t r[6];
        if (getrandom(r, sizeof(r), 0) != (ssize_t)sizeof(r)) {
            return NULL;
        }
        for (int i = 0; i < 6; i++) {
            tmpl[n - 6 + i] = set[r[i] % (sizeof(set) - 1)];
        }
        if (mkdir(tmpl, 0700) == 0) {
            return tmpl;
        }
        if (errno != EEXIST) {
            return NULL;
        }
    }
    errno = EEXIST;
    return NULL;
}
