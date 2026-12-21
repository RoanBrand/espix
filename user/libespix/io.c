/* POSIX file calls as espix syscalls. off_t is 64 bits here (cmake/offt64.h). */
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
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

ssize_t pread(int fd, void *buf, size_t n, off_t off)
{
    return espix_ret(espix_sys5(ESPIX_SYS_PREAD, fd, buf, n, (uint32_t)off, (uint32_t)((uint64_t)off >> 32)));
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t off)
{
    return espix_ret(espix_sys5(ESPIX_SYS_PWRITE, fd, buf, n, (uint32_t)off, (uint32_t)((uint64_t)off >> 32)));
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
    return espix_ret(espix_sys3(ESPIX_SYS_OPEN, path, flags, mode));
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
    return espix_ret(espix_sys5(ESPIX_SYS_OPENAT, dirfd, path, flags, mode, 0));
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
    const long r = espix_sys5(ESPIX_SYS_LSEEK, fd, (uint32_t)off, (uint32_t)((uint64_t)off >> 32), whence, &pos);
    return (r < 0) ? espix_ret(r) : (off_t)pos;
}

static int to_stat(long r, const struct espix_stat *e, struct stat *st)
{
    if (r < 0) {
        return espix_ret(r);
    }
    *st = (struct stat){
        .st_dev = e->dev, .st_ino = e->ino, .st_mode = e->mode, .st_nlink = e->nlink,
        .st_uid = e->uid, .st_gid = e->gid, .st_rdev = e->rdev, .st_size = (off_t)e->size,
        .st_blksize = e->blksize, .st_blocks = e->blocks,
    };
    st->st_atime = (time_t)e->atime;
    st->st_mtime = (time_t)e->mtime;
    st->st_ctime = (time_t)e->ctime;
    return 0;
}

int fstat(int fd, struct stat *st)
{
    struct espix_stat e;
    return to_stat(espix_sys2(ESPIX_SYS_FSTAT, fd, &e), &e, st);
}

int stat(const char *path, struct stat *st)
{
    struct espix_stat e;
    return to_stat(espix_sys2(ESPIX_SYS_STAT, path, &e), &e, st);
}

/* No symlinks in espix; lstat is stat, and readlinkat answers /proc's exe links. */
int lstat(const char *path, struct stat *st)
{
    return stat(path, st);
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

int unlink(const char *path)
{
    return espix_ret(espix_sys1(ESPIX_SYS_UNLINK, path));
}

int rename(const char *from, const char *to)
{
    return espix_ret(espix_sys2(ESPIX_SYS_RENAME, from, to));
}

int mkdir(const char *path, mode_t mode)
{
    return espix_ret(espix_sys2(ESPIX_SYS_MKDIR, path, mode));
}

int rmdir(const char *path)
{
    return espix_ret(espix_sys1(ESPIX_SYS_RMDIR, path));
}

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

int utime(const char *path, const struct utimbuf *times)
{
    struct espix_utimbuf u;
    if (times != NULL) {
        u.actime  = times->actime;
        u.modtime = times->modtime;
    }
    return espix_ret(espix_sys2(ESPIX_SYS_UTIME, path, times != NULL ? &u : NULL));
}

int dup(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_DUP, fd));
}

int dup2(int fd, int newfd)
{
    return espix_ret(espix_sys2(ESPIX_SYS_DUP2, fd, newfd));
}

int fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return espix_ret(espix_sys3(ESPIX_SYS_FCNTL, fd, cmd, arg));
}

int isatty(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_ISATTY, fd)) == 1;
}

/* espix's filesystems have no access(); answered from stat() and the owner's bits. */
int access(const char *path, int how)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    const mode_t bits = (st.st_uid == geteuid()) ? (st.st_mode >> 6) : (st.st_gid == getegid()) ? (st.st_mode >> 3) : st.st_mode;
    if (((how & R_OK) && !(bits & 4)) || ((how & W_OK) && !(bits & 2)) || ((how & X_OK) && !(bits & 1))) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

/* Seconds are what UTIME carries; UTIME_OMIT keeps a time by reading it back first. */
static int set_times(const char *path, const struct timespec ts[2])
{
    if (ts == NULL || (ts[0].tv_nsec == UTIME_NOW && ts[1].tv_nsec == UTIME_NOW)) {
        return utime(path, NULL);
    }
    struct stat st;
    if ((ts[0].tv_nsec == UTIME_OMIT || ts[1].tv_nsec == UTIME_OMIT) && stat(path, &st) != 0) {
        return -1;
    }
    const time_t now = time(NULL);
    struct utimbuf u;
    u.actime  = (ts[0].tv_nsec == UTIME_OMIT) ? st.st_atime : (ts[0].tv_nsec == UTIME_NOW) ? now : ts[0].tv_sec;
    u.modtime = (ts[1].tv_nsec == UTIME_OMIT) ? st.st_mtime : (ts[1].tv_nsec == UTIME_NOW) ? now : ts[1].tv_sec;
    return utime(path, &u);
}

int utimensat(int dirfd, const char *path, const struct timespec ts[2], int flags)
{
    (void)flags;
    if (dirfd != AT_FDCWD && path[0] != '/') {
        errno = ENOSYS;
        return -1;
    }
    return set_times(path, ts);
}

int utimes(const char *path, const struct timeval tv[2])
{
    if (tv == NULL) {
        return utime(path, NULL);
    }
    const struct timespec ts[2] = { { tv[0].tv_sec, tv[0].tv_usec * 1000 }, { tv[1].tv_sec, tv[1].tv_usec * 1000 } };
    return set_times(path, ts);
}

int lutimes(const char *path, const struct timeval tv[2])
{
    return utimes(path, tv);
}

/* No descriptor remembers its path, which is all espix sets an owner, a mode or times by. */
int futimens(int fd, const struct timespec ts[2])
{
    (void)fd;
    (void)ts;
    errno = ENOSYS;
    return -1;
}

int fchmod(int fd, mode_t mode)
{
    (void)fd;
    (void)mode;
    errno = ENOSYS;
    return -1;
}

int fchown(int fd, uid_t uid, gid_t gid)
{
    (void)fd;
    (void)uid;
    (void)gid;
    errno = ENOSYS;
    return -1;
}

int fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags)
{
    return espix_ret(espix_sys5(ESPIX_SYS_FCHOWNAT, dirfd, path, (long)uid, (long)gid, flags));
}

int chown(const char *path, uid_t uid, gid_t gid)  { return fchownat(AT_FDCWD, path, uid, gid, 0); }
int lchown(const char *path, uid_t uid, gid_t gid) { return fchownat(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW); }

/* espix's filesystems hold no symbolic links, device nodes or FIFOs. */
int symlink(const char *target, const char *path)
{
    (void)target;
    (void)path;
    errno = EPERM;
    return -1;
}

int mknod(const char *path, mode_t mode, dev_t dev)
{
    (void)path;
    (void)mode;
    (void)dev;
    errno = EPERM;
    return -1;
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
