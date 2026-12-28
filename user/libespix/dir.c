/* Directories over getdents64, and the working directory. */
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sys.h"

typedef struct {
    DIR           dir;      /* picolibc's public head */
    int           fd;
    int           pos, len;
    struct dirent ent;
    char          buf[1024] __attribute__((aligned(8)));
} espix_dir_t;

int dirfd(DIR *dir)
{
    if (dir == NULL) {
        errno = EINVAL;
        return -1;
    }
    return ((espix_dir_t *)dir)->fd;
}

DIR *fdopendir(int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return NULL;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return NULL;
    }
    espix_dir_t *d = calloc(1, sizeof(*d));
    if (d == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    d->fd = fd;
    return &d->dir;
}

DIR *opendir(const char *path)
{
    const int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        return NULL;
    }
    espix_dir_t *d = calloc(1, sizeof(*d));
    if (d == NULL) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    d->fd = fd;
    return &d->dir;
}

struct dirent *readdir(DIR *dir)
{
    espix_dir_t *d = (espix_dir_t *)dir;
    if (d->pos >= d->len) {
        const long n = espix_sys3(ESPIX_SYS_GETDENTS64, d->fd, d->buf, sizeof(d->buf));
        if (n <= 0) {
            if (n < 0) {
                errno = (int)-n;
            }
            return NULL;
        }
        d->len = (int)n;
        d->pos = 0;
    }
    const struct espix_dirent *e = (const struct espix_dirent *)(d->buf + d->pos);
    d->pos += e->reclen;
    d->ent.d_ino   = e->ino;
    d->ent.d_ino16 = (unsigned short)e->ino;
    d->ent.d_type  = e->type;
    strlcpy(d->ent.d_name, e->name, sizeof(d->ent.d_name));
    return &d->ent;
}

int readdir_r(DIR *dir, struct dirent *entry, struct dirent **result)
{
    const int saved = errno;
    errno = 0;
    struct dirent *e = readdir(dir);
    if (e == NULL) {
        const int err = errno;
        errno = saved;
        *result = NULL;
        return err;
    }
    *entry  = *e;
    *result = entry;
    errno = saved;
    return 0;
}

void rewinddir(DIR *dir)
{
    espix_dir_t *d = (espix_dir_t *)dir;
    d->pos = d->len = 0;
    lseek(d->fd, 0, SEEK_SET);
}

int closedir(DIR *dir)
{
    espix_dir_t *d = (espix_dir_t *)dir;
    const int r = close(d->fd);
    free(d);
    return r;
}

int chdir(const char *path)
{
    return espix_ret(espix_sys1(ESPIX_SYS_CHDIR, path));
}

int fchdir(int fd)
{
    return espix_ret(espix_sys1(ESPIX_SYS_FCHDIR, fd));
}

char *getcwd(char *buf, size_t size)
{
    char *const own = (buf == NULL) ? malloc(size != 0 ? size : (size = 256)) : NULL;
    if (buf == NULL && own == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    if (espix_ret(espix_sys2(ESPIX_SYS_GETCWD, buf != NULL ? buf : own, size)) < 0) {
        free(own);
        return NULL;
    }
    return buf != NULL ? buf : own;
}

/* A link has no mode of its own to change: Linux's EOPNOTSUPP. */
int fchmodat(int dirfd, const char *path, mode_t mode, int flags)
{
    struct stat st;
    if ((flags & AT_SYMLINK_NOFOLLOW) && fstatat(dirfd, path, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)) {
        errno = EOPNOTSUPP;
        return -1;
    }
    return espix_ret(espix_sys3(ESPIX_SYS_FCHMODAT, dirfd, path, mode));
}

int chmod(const char *path, mode_t mode)
{
    return fchmodat(AT_FDCWD, path, mode, 0);
}

/* realpath(): by component, `out` followed so far and `rest` to come. */
char *realpath(const char *path, char *resolved)
{
    if (path == NULL || path[0] == '\0') {
        errno = (path == NULL) ? EINVAL : ENOENT;
        return NULL;
    }
    char out[PATH_MAX], rest[PATH_MAX], target[PATH_MAX];
    if (path[0] == '/') {
        out[0] = '\0';
    } else if (getcwd(out, sizeof(out)) == NULL) {
        return NULL;
    }
    if (strcmp(out, "/") == 0) {
        out[0] = '\0';
    }
    if (strlcpy(rest, path, sizeof(rest)) >= sizeof(rest)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    int left = 40;
    for (char *p = rest; *(p += strspn(p, "/")) != '\0'; ) {
        const size_t len = strcspn(p, "/");
        const size_t at  = strlen(out);
        const char *const name = p;
        p += len;
        if (len == 1 && name[0] == '.') {
            continue;
        }
        if (len == 2 && name[0] == '.' && name[1] == '.') {
            char *const slash = strrchr(out, '/');
            if (slash != NULL) {
                *slash = '\0';
            }
            continue;
        }
        if (at + 1 + len >= sizeof(out)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        out[at] = '/';
        memcpy(out + at + 1, name, len);
        out[at + 1 + len] = '\0';

        struct stat st;
        if (lstat(out, &st) != 0) {
            return NULL;
        }
        if (!S_ISLNK(st.st_mode)) {
            if (*p != '\0' && !S_ISDIR(st.st_mode)) {
                errno = ENOTDIR;
                return NULL;
            }
            continue;
        }
        const ssize_t n = (left-- > 0) ? readlink(out, target, sizeof(target)) : (errno = ELOOP, -1);
        if (n < 0) {
            return NULL;
        }
        if ((size_t)n + strlen(p) >= sizeof(rest)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        memmove(rest + n, p, strlen(p) + 1);
        memcpy(rest, target, (size_t)n);
        p = rest;
        out[(target[0] == '/') ? 0 : at] = '\0';
    }
    if (out[0] == '\0') {
        strcpy(out, "/");
    }
    return (resolved != NULL) ? strcpy(resolved, out) : strdup(out);
}
