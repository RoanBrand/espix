/* Filesystem statistics. */
#include <sys/statfs.h>
#include <sys/statvfs.h>

#include "sys.h"

static int vfs_out(long r, const struct espix_statfs *k, struct statvfs *v)
{
    if (r == 0) {
        *v = (struct statvfs){
            .f_bsize = k->bsize, .f_frsize = k->frsize, .f_blocks = k->blocks, .f_bfree = k->bfree,
            .f_bavail = k->bavail, .f_files = k->files, .f_ffree = k->ffree, .f_favail = k->ffree,
            .f_fsid = (unsigned long)k->fsid[0], .f_flag = k->flags, .f_namemax = k->namelen,
        };
    }
    return (int)espix_ret(r);
}

static int fs_out(long r, const struct espix_statfs *k, struct statfs *s)
{
    if (r == 0) {
        *s = (struct statfs){
            .f_type = k->type, .f_bsize = k->bsize, .f_blocks = k->blocks, .f_bfree = k->bfree,
            .f_bavail = k->bavail, .f_files = k->files, .f_ffree = k->ffree,
            .f_fsid = { k->fsid[0], k->fsid[1] }, .f_namelen = k->namelen, .f_frsize = k->frsize, .f_flags = k->flags,
        };
    }
    return (int)espix_ret(r);
}

int statvfs(const char *path, struct statvfs *buf)
{
    struct espix_statfs k;
    return vfs_out(espix_sys3(ESPIX_SYS_STATFS, path, sizeof(k), &k), &k, buf);
}

int fstatvfs(int fd, struct statvfs *buf)
{
    struct espix_statfs k;
    return vfs_out(espix_sys3(ESPIX_SYS_FSTATFS, fd, sizeof(k), &k), &k, buf);
}

int statfs(const char *path, struct statfs *buf)
{
    struct espix_statfs k;
    return fs_out(espix_sys3(ESPIX_SYS_STATFS, path, sizeof(k), &k), &k, buf);
}

int fstatfs(int fd, struct statfs *buf)
{
    struct espix_statfs k;
    return fs_out(espix_sys3(ESPIX_SYS_FSTATFS, fd, sizeof(k), &k), &k, buf);
}
