/*
 * Files in memory, on /run, gone with a reboot: Linux's tmpfs.
 *
 * What is here is names, owners and times. A file's bytes are its pages (pages.c), those a mapping shares
 * with every other, so memory passed from one program to another is never copied. They are its node's while
 * it is open and wait here while it is not. A page nobody has written takes no memory and reads as zeros.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_vfs_priv.h"

#define TAG "fs"
#define TOP "/run"

typedef struct mfile {
    struct mfile *next;         /* by number, which a listing goes by */
    struct mfile *dir;          /* NULL for the top */
    char         *name;
    char         *target;       /* a symbolic link's */
    uint32_t      ino;
    mode_t        mode;
    uint16_t      uid, gid;
    time_t        mtime, ctime;
    off_t         size;
    struct espix_file_part *parts;
    int           nparts, capparts;
} mfile_t;

typedef struct {
    DIR           dir;          /* first: esp_vfs writes in it */
    struct dirent ent;
    uint32_t      of, at;       /* the directory, and the last one given */
} mdir_t;

static mfile_t          *s_files;       /* the top is the first */
static uint32_t          s_ino;
static SemaphoreHandle_t s_lock;        /* a listing and a chmod come without the mount's */

static void enter(void)
{
    espix_proc_nokill_enter();
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void leave(void)
{
    xSemaphoreGive(s_lock);
    espix_proc_nokill_leave();
}

/* What a call answers: 0, or -1 with errno. */
static int out(int why)
{
    leave();
    if (why != 0) {
        errno = why;
    }
    return (why == 0) ? 0 : -1;
}

typedef struct {
    mfile_t    *f;              /* NULL when it is not there */
    int         why;            /* and the errno for that */
    mfile_t    *dir;            /* where it could be made, or NULL */
    const char *name;
} found_t;

static found_t find(const char *path)
{
    mfile_t *at = s_files;
    for (const char *p = path + strlen(TOP); *p == '/' && p[1] != '\0'; ) {
        const size_t n = strcspn(++p, "/");
        if (!S_ISDIR(at->mode)) {
            return (found_t){ .why = ENOTDIR };
        }
        mfile_t *f = s_files;
        while (f != NULL && (f->dir != at || strncmp(f->name, p, n) != 0 || f->name[n] != '\0')) {
            f = f->next;
        }
        if (f == NULL) {
            return (found_t){ .why = ENOENT, .dir = (p[n] == '\0') ? at : NULL, .name = p };
        }
        at = f;
        p += n;
    }
    return (found_t){ .f = at };
}

static mfile_t *by_ino(uint32_t ino)
{
    mfile_t *f = s_files;
    while (f != NULL && f->ino != ino) {
        f = f->next;
    }
    return f;
}

static bool empty(const mfile_t *dir)
{
    const mfile_t *f = s_files;
    while (f != NULL && f->dir != dir) {
        f = f->next;
    }
    return f == NULL;
}

static void touch(mfile_t *f)
{
    if (f != NULL) {
        f->mtime = f->ctime = time(NULL);
    }
}

static char *copy(const char *s)
{
    const size_t n = strlen(s) + 1;
    char *const p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return (p != NULL) ? memcpy(p, s, n) : NULL;
}

/* A new one, last in the list; NULL when out of memory. */
static mfile_t *make(mfile_t *dir, const char *name, mode_t mode)
{
    mfile_t *const f = heap_caps_calloc(1, sizeof(*f), MALLOC_CAP_SPIRAM);
    char *const n = copy(name);
    if (f == NULL || n == NULL) {
        free(f);
        free(n);
        return NULL;
    }
    f->dir  = dir;
    f->name = n;
    f->mode = mode;
    f->ino  = ++s_ino;
    touch(f);
    touch(dir);
    mfile_t **last = &s_files;
    while (*last != NULL) {
        last = &(*last)->next;
    }
    *last = f;
    return f;
}

static void forget(mfile_t *f)
{
    mfile_t **pp = &s_files;
    while (*pp != f) {
        pp = &(*pp)->next;
    }
    *pp = f->next;
    touch(f->dir);
    node_t n = { .parts = f->parts, .nparts = f->nparts };
    espix_pages_drop(&n);
    free(f->target);
    free(f->name);
    free(f);
}

static void fill(const mfile_t *f, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino     = (ino_t)f->ino;
    st->st_mode    = f->mode;
    st->st_nlink   = 1;
    st->st_uid     = f->uid;
    st->st_gid     = f->gid;
    st->st_size    = (f->target != NULL) ? (off_t)strlen(f->target) : f->size;
    st->st_atime   = st->st_mtime = f->mtime;
    st->st_ctime   = f->ctime;
    st->st_blksize = 4096;
}

/* ------------------------------------------------------------------ */
/* An open file; its number is its inode's                             */
/* ------------------------------------------------------------------ */

static int mem_open(void *ctx, const char *path, int flags, int mode)
{
    (void)ctx;
    enter();
    found_t at = find(path);
    if ((flags & O_CREAT) && at.dir != NULL) {
        at.f   = make(at.dir, at.name, S_IFREG | (mode & 07777));
        at.why = ENOSPC;
    }
    const int why = (at.f == NULL) ? at.why : S_ISDIR(at.f->mode) ? EISDIR : 0;
    const int fd  = (why == 0) ? (int)at.f->ino : -1;
    return (out(why) == 0) ? fd : -1;
}

static int mem_close(void *ctx, int fd)
{
    (void)ctx, (void)fd;
    return 0;
}

static int mem_fstat(void *ctx, int fd, struct stat *st)
{
    (void)ctx;
    enter();
    const mfile_t *const f = by_ino((uint32_t)fd);
    if (f != NULL) {
        fill(f, st);
    }
    return out((f != NULL) ? 0 : EBADF);
}

void espix_mem_take(node_t *n)
{
    enter();
    mfile_t *const f = by_ino((uint32_t)n->lower_fd);
    n->parts    = f->parts;
    n->nparts   = f->nparts;
    n->capparts = f->capparts;
    f->parts    = NULL;
    f->nparts   = f->capparts = 0;
    leave();
}

void espix_mem_give(node_t *n)
{
    enter();
    mfile_t *const f = by_ino((uint32_t)n->lower_fd);
    if (f != NULL) {
        f->parts    = n->parts;
        f->nparts   = n->nparts;
        f->capparts = n->capparts;
        n->parts    = NULL;
        n->nparts   = n->capparts = 0;
    }
    leave();
}

void espix_mem_wrote(const node_t *n)
{
    enter();
    mfile_t *const f = by_ino((uint32_t)n->lower_fd);
    if (f != NULL) {
        f->size = n->size;
        touch(f);
    }
    leave();
}

/* ------------------------------------------------------------------ */
/* Names                                                               */
/* ------------------------------------------------------------------ */

static int mem_stat(void *ctx, const char *path, struct stat *st)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    if (at.f != NULL) {
        fill(at.f, st);
    }
    return out(at.why);
}

static int mem_unlink(void *ctx, const char *path)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const int why = (at.f == NULL) ? at.why : S_ISDIR(at.f->mode) ? EISDIR : 0;
    if (why == 0) {
        forget(at.f);
    }
    return out(why);
}

static int rmdir_why(const mfile_t *f)
{
    return (f->dir == NULL) ? EBUSY : !S_ISDIR(f->mode) ? ENOTDIR : !empty(f) ? ENOTEMPTY : 0;
}

static int mem_rmdir(void *ctx, const char *path)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const int why = (at.f == NULL) ? at.why : rmdir_why(at.f);
    if (why == 0) {
        forget(at.f);
    }
    return out(why);
}

static int mem_rename(void *ctx, const char *from, const char *to)
{
    (void)ctx;
    enter();
    const found_t src = find(from), dst = find(to);
    mfile_t *const f = src.f, *const old = dst.f, *const dir = (old != NULL) ? old->dir : dst.dir;
    int why = (f == NULL) ? src.why : (f->dir == NULL) ? EBUSY : (dir == NULL) ? dst.why : 0;
    for (const mfile_t *up = dir; why == 0 && up != NULL; up = up->dir) {
        why = (up == f) ? EINVAL : 0;           /* into itself */
    }
    if (why == 0 && old != NULL && old != f) {
        why = S_ISDIR(f->mode) ? rmdir_why(old) : S_ISDIR(old->mode) ? EISDIR : 0;
    }
    if (why == 0 && old != f) {
        char *const name = copy((old != NULL) ? old->name : dst.name);
        if (name == NULL) {
            return out(ENOSPC);
        }
        if (old != NULL) {
            forget(old);
        }
        touch(f->dir);
        touch(dir);
        free(f->name);
        f->name  = name;
        f->dir   = dir;
        f->ctime = dir->mtime;
    }
    return out(why);
}

static int mem_utime(void *ctx, const char *path, const struct utimbuf *t)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    if (at.f != NULL) {
        touch(at.f);
        at.f->mtime = (t != NULL) ? t->modtime : at.f->mtime;
    }
    return out(at.why);
}

static DIR *mem_opendir(void *ctx, const char *path)
{
    (void)ctx;
    mdir_t *const d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM);
    if (d == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    enter();
    const found_t at = find(path);
    const int why = (at.f == NULL) ? at.why : S_ISDIR(at.f->mode) ? 0 : ENOTDIR;
    if (why == 0) {
        d->of = at.f->ino;
    }
    if (out(why) != 0) {
        free(d);
        return NULL;
    }
    return &d->dir;
}

static struct dirent *mem_readdir(void *ctx, DIR *dir)
{
    (void)ctx;
    mdir_t *const d = (mdir_t *)dir;
    enter();
    const mfile_t *f = s_files;
    while (f != NULL && (f->ino <= d->at || f->dir == NULL || f->dir->ino != d->of)) {
        f = f->next;
    }
    if (f != NULL) {
        d->at         = f->ino;
        d->ent.d_ino  = (ino_t)f->ino;
        d->ent.d_type = S_ISDIR(f->mode) ? DT_DIR : S_ISLNK(f->mode) ? DT_LNK : S_ISSOCK(f->mode) ? DT_SOCK : DT_REG;
        strlcpy(d->ent.d_name, f->name, sizeof(d->ent.d_name));
    }
    leave();
    return (f != NULL) ? &d->ent : NULL;
}

static int mem_readdir_r(void *ctx, DIR *dir, struct dirent *entry, struct dirent **result)
{
    const struct dirent *const e = mem_readdir(ctx, dir);
    if (e != NULL) {
        *entry = *e;
    }
    *result = (e != NULL) ? entry : NULL;
    return 0;
}

static long mem_telldir(void *ctx, DIR *dir)
{
    (void)ctx;
    return (long)((mdir_t *)dir)->at;
}

static void mem_seekdir(void *ctx, DIR *dir, long at)
{
    (void)ctx;
    ((mdir_t *)dir)->at = (uint32_t)at;
}

static int mem_closedir(void *ctx, DIR *dir)
{
    (void)ctx;
    free(dir);
    return 0;
}

/* ------------------------------------------------------------------ */
/* What is made in one go, with its owner                              */
/* ------------------------------------------------------------------ */

static int make_at(const char *path, mode_t mode, uint16_t uid, uint16_t gid, const char *target, uint32_t *ino)
{
    enter();
    const found_t at = find(path);
    if (at.dir == NULL) {
        return out((at.f != NULL) ? EEXIST : at.why);
    }
    char *const    t = (target != NULL) ? copy(target) : NULL;
    mfile_t *const f = (target == NULL || t != NULL) ? make(at.dir, at.name, mode) : NULL;
    if (f == NULL) {
        free(t);
        return out(ENOSPC);
    }
    f->target = t;
    f->uid    = uid;
    f->gid    = gid;
    if (ino != NULL) {
        *ino = f->ino;
    }
    return out(0);
}

static int mem_mkdir(void *ctx, const char *path, mode_t mode)
{
    (void)ctx;
    return make_at(path, S_IFDIR | (mode & 07777), 0, 0, NULL, NULL);
}

static int mem_symlink(void *ctx, const char *target, const char *path, uint16_t uid, uint16_t gid)
{
    (void)ctx;
    return make_at(path, S_IFLNK | 0777, uid, gid, target, NULL);
}

static int mem_mksock(void *ctx, const char *path, mode_t mode, uint16_t uid, uint16_t gid, uint32_t *ino)
{
    (void)ctx;
    return make_at(path, S_IFSOCK | mode, uid, gid, NULL, ino);
}

static int mem_setattr(void *ctx, const char *path, mode_t mode, uint16_t uid, uint16_t gid)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    if (at.f != NULL) {
        at.f->mode  = (at.f->mode & S_IFMT) | (mode & 07777);
        at.f->uid   = uid;
        at.f->gid   = gid;
        at.f->ctime = time(NULL);
    }
    return out(at.why);
}

static ssize_t mem_readlink(void *ctx, const char *path, char *buf, size_t len)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const bool    is = at.f != NULL && at.f->target != NULL;
    const size_t  n  = is ? strnlen(at.f->target, len) : 0;
    memcpy(buf, is ? at.f->target : "", n);
    return (out((at.f == NULL) ? at.why : is ? 0 : EINVAL) == 0) ? (ssize_t)n : -1;
}

static int mem_inode(void *ctx, const char *path, uint32_t *ino)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    *ino = (at.f != NULL) ? at.f->ino : 0;
    return out(at.why);
}

static const esp_vfs_dir_ops_t s_dir = {
    .stat_p      = mem_stat,
    .unlink_p    = mem_unlink,
    .rename_p    = mem_rename,
    .opendir_p   = mem_opendir,
    .readdir_p   = mem_readdir,
    .readdir_r_p = mem_readdir_r,
    .telldir_p   = mem_telldir,
    .seekdir_p   = mem_seekdir,
    .closedir_p  = mem_closedir,
    .mkdir_p     = mem_mkdir,
    .rmdir_p     = mem_rmdir,
    .utime_p     = mem_utime,
};

/* No read, write or truncate: node.c does those on the pages. */
static const esp_vfs_fs_ops_t s_ops = {
    .open_p  = mem_open,
    .close_p = mem_close,
    .fstat_p = mem_fstat,
    .fsync_p = mem_close,
    .dir     = &s_dir,
};

static const espix_fs_meta_ops_t s_meta = {
    .setattr  = mem_setattr,
    .symlink  = mem_symlink,
    .readlink = mem_readlink,
    .mksock   = mem_mksock,
    .inode    = mem_inode,
    .memory   = true,
};

void espix_fs_stat_mem(uint64_t *total, uint64_t *avail)
{
    *avail = espix_pages_room();
    *total = *avail;
    enter();
    for (const mfile_t *f = s_files; f != NULL; f = f->next) {
        *total += (uint64_t)(f->size + 4095) & ~4095ull;
    }
    leave();
}

int espix_fs_memfile(void)
{
    static uint32_t s_seq;
    char path[32];
    snprintf(path, sizeof(path), TOP "/.memfd%u", (unsigned)__atomic_fetch_add(&s_seq, 1, __ATOMIC_RELAXED));
    /* Whoever asks: a confined program does not see /run. */
    espix_fs_priv_begin();
    const int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0777);
    if (fd >= 0) {
        (void)unlink(path);
    }
    espix_fs_priv_end();
    return fd;
}

esp_err_t espix_mem_mount(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL || make(NULL, "", S_IFDIR | 0755) == NULL || make(s_files, "shm", S_IFDIR | 01777) == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no " TOP ": out of memory");
        return ESP_ERR_NO_MEM;
    }
    return espix_vfs_add_mount(TOP, &s_ops, s_files, ESPIX_FS_META_LOWER, &s_meta, ESPIX_FS_OWNER_RULE, ESPIX_FS_OWNER_RULE);
}
