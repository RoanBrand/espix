/*
 * Files in memory, on /run, gone with a reboot: Linux's tmpfs.
 *
 * What is here is names, and the files they name, with owners and times. A file's bytes are its pages (pages.c),
 * those a mapping shares with every other, so memory passed from one program to another is never copied. They are
 * its node's while it is open and wait here while it is not. A page nobody has written takes no memory and reads
 * as zeros.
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

typedef struct {
    uint32_t      ino;
    uint16_t      names;        /* how many it has; a directory one */
    uint16_t      uid, gid;
    mode_t        mode;
    time_t        mtime, ctime;
    off_t         size;
    char         *target;       /* a symbolic link's */
    struct espix_file_part *parts;
    int           nparts, capparts;
} mfile_t;

typedef struct mname {
    struct mname *next;         /* by number, which a listing goes by */
    struct mname *dir;          /* NULL for the top */
    mfile_t      *file;
    char         *name;
    uint32_t      no;
} mname_t;

typedef struct {
    DIR           dir;          /* first: esp_vfs writes in it */
    struct dirent ent;
    uint32_t      of, at;       /* the directory's number, and the last name's given */
    uint32_t      ino;          /* and that of its file */
} mdir_t;

static mname_t          *s_names;       /* the top is the first */
static uint32_t          s_no;          /* the last given, to a name or a file */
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

static bool is_dir(const mname_t *n)
{
    return S_ISDIR(n->file->mode);
}

typedef struct {
    mname_t    *n;              /* NULL when it is not there */
    int         why;            /* and the errno for that */
    mname_t    *dir;            /* where it could be made, or NULL */
    const char *name;
} found_t;

static found_t find(const char *path)
{
    mname_t *at = s_names;
    for (const char *p = path + strlen(TOP); *p == '/' && p[1] != '\0'; ) {
        const size_t len = strcspn(++p, "/");
        if (!is_dir(at)) {
            return (found_t){ .why = ENOTDIR };
        }
        mname_t *n = s_names;
        while (n != NULL && (n->dir != at || strncmp(n->name, p, len) != 0 || n->name[len] != '\0')) {
            n = n->next;
        }
        if (n == NULL) {
            return (found_t){ .why = ENOENT, .dir = (p[len] == '\0') ? at : NULL, .name = p };
        }
        at = n;
        p += len;
    }
    return (found_t){ .n = at };
}

static mfile_t *by_ino(uint32_t ino)
{
    const mname_t *n = s_names;
    while (n != NULL && n->file->ino != ino) {
        n = n->next;
    }
    return (n != NULL) ? n->file : NULL;
}

static bool empty(const mname_t *dir)
{
    const mname_t *n = s_names;
    while (n != NULL && n->dir != dir) {
        n = n->next;
    }
    return n == NULL;
}

static void touch(mfile_t *f)
{
    f->mtime = f->ctime = time(NULL);
}

static char *copy(const char *s)
{
    const size_t n = strlen(s) + 1;
    char *const p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return (p != NULL) ? memcpy(p, s, n) : NULL;
}

/* A name for f, last in the list; false when out of memory. */
static bool add(mname_t *dir, const char *name, mfile_t *f)
{
    mname_t *const n = heap_caps_calloc(1, sizeof(*n), MALLOC_CAP_SPIRAM);
    char *const    s = copy(name);
    if (n == NULL || s == NULL) {
        free(n);
        free(s);
        return false;
    }
    *n = (mname_t){ .dir = dir, .file = f, .name = s, .no = ++s_no };
    f->names++;
    f->ctime = time(NULL);
    if (dir != NULL) {
        touch(dir->file);
    }
    mname_t **last = &s_names;
    while (*last != NULL) {
        last = &(*last)->next;
    }
    *last = n;
    return true;
}

/* A new file; NULL when out of memory. */
static mfile_t *make(mname_t *dir, const char *name, mode_t mode)
{
    mfile_t *const f = heap_caps_calloc(1, sizeof(*f), MALLOC_CAP_SPIRAM);
    if (f == NULL) {
        return NULL;
    }
    f->mode = mode;
    f->ino  = ++s_no;
    touch(f);
    if (!add(dir, name, f)) {
        free(f);
        return NULL;
    }
    return f;
}

/* A name less, and with its last the file. */
static void forget(mname_t *n)
{
    mname_t **pp = &s_names;
    while (*pp != n) {
        pp = &(*pp)->next;
    }
    *pp = n->next;
    touch(n->dir->file);
    mfile_t *const f = n->file;
    f->ctime = time(NULL);
    if (--f->names == 0) {
        node_t pages = { .parts = f->parts, .nparts = f->nparts };
        espix_pages_drop(&pages);
        free(f->target);
        free(f);
    }
    free(n->name);
    free(n);
}

static void fill(const mfile_t *f, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    espix_fs_set_ino(st, f->ino);
    st->st_mode    = f->mode;
    st->st_nlink   = f->names;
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
    const found_t at = find(path);
    const bool    makes = (flags & O_CREAT) && at.dir != NULL;
    const mfile_t *const f = makes ? make(at.dir, at.name, S_IFREG | (mode & 07777)) : (at.n != NULL) ? at.n->file : NULL;
    const int why = (f == NULL) ? (makes ? ENOSPC : at.why) : S_ISDIR(f->mode) ? EISDIR : 0;
    const int fd  = (why == 0) ? (int)f->ino : -1;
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
    if (at.n != NULL) {
        fill(at.n->file, st);
    }
    return out(at.why);
}

static int mem_unlink(void *ctx, const char *path)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const int why = (at.n == NULL) ? at.why : is_dir(at.n) ? EISDIR : 0;
    if (why == 0) {
        forget(at.n);
    }
    return out(why);
}

static int rmdir_why(const mname_t *n)
{
    return (n->dir == NULL) ? EBUSY : !is_dir(n) ? ENOTDIR : !empty(n) ? ENOTEMPTY : 0;
}

static int mem_rmdir(void *ctx, const char *path)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const int why = (at.n == NULL) ? at.why : rmdir_why(at.n);
    if (why == 0) {
        forget(at.n);
    }
    return out(why);
}

static int mem_rename(void *ctx, const char *from, const char *to)
{
    (void)ctx;
    enter();
    const found_t src = find(from), dst = find(to);
    mname_t *const n = src.n, *const old = dst.n, *const dir = (old != NULL) ? old->dir : dst.dir;
    int why = (n == NULL) ? src.why : (n->dir == NULL) ? EBUSY : (dir == NULL) ? dst.why : 0;
    for (const mname_t *up = dir; why == 0 && up != NULL; up = up->dir) {
        why = (up == n) ? EINVAL : 0;           /* into itself */
    }
    if (why != 0 || (old != NULL && old->file == n->file)) {
        return out(why);                        /* two names of one file stay */
    }
    if (old != NULL) {
        why = is_dir(n) ? rmdir_why(old) : is_dir(old) ? EISDIR : 0;
    }
    char *const name = (why == 0) ? copy((old != NULL) ? old->name : dst.name) : NULL;
    if (name == NULL) {
        return out((why != 0) ? why : ENOSPC);
    }
    if (old != NULL) {
        forget(old);
    }
    touch(n->dir->file);
    touch(dir->file);
    free(n->name);
    n->name        = name;
    n->dir         = dir;
    n->file->ctime = dir->file->mtime;
    return out(0);
}

static int mem_link(void *ctx, const char *from, const char *to)
{
    (void)ctx;
    enter();
    const found_t src = find(from), dst = find(to);
    return out((src.n == NULL) ? src.why : (dst.n != NULL) ? EEXIST : (dst.dir == NULL) ? dst.why
               : is_dir(src.n) ? EPERM : add(dst.dir, dst.name, src.n->file) ? 0 : ENOSPC);
}

static int mem_utime(void *ctx, const char *path, const struct utimbuf *t)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    if (at.n != NULL) {
        touch(at.n->file);
        at.n->file->mtime = (t != NULL) ? t->modtime : at.n->file->mtime;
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
    const int why = (at.n == NULL) ? at.why : is_dir(at.n) ? 0 : ENOTDIR;
    if (why == 0) {
        d->of = at.n->no;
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
    const mname_t *n = s_names;
    while (n != NULL && (n->no <= d->at || n->dir == NULL || n->dir->no != d->of)) {
        n = n->next;
    }
    if (n != NULL) {
        const mode_t mode = n->file->mode;
        d->at         = n->no;
        d->ino        = n->file->ino;
        d->ent.d_type = S_ISDIR(mode) ? DT_DIR : S_ISLNK(mode) ? DT_LNK : S_ISSOCK(mode) ? DT_SOCK
                      : S_ISFIFO(mode) ? DT_FIFO : DT_REG;
        strlcpy(d->ent.d_name, n->name, sizeof(d->ent.d_name));
    }
    leave();
    return (n != NULL) ? &d->ent : NULL;
}

static uint32_t mem_entry_ino(DIR *dir)
{
    return ((const mdir_t *)dir)->ino;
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

static int make_at(const char *path, mode_t mode, uint16_t uid, uint16_t gid, const char *target)
{
    enter();
    const found_t at = find(path);
    if (at.dir == NULL) {
        return out((at.n != NULL) ? EEXIST : at.why);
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
    return out(0);
}

static int mem_mkdir(void *ctx, const char *path, mode_t mode)
{
    (void)ctx;
    return make_at(path, S_IFDIR | (mode & 07777), 0, 0, NULL);
}

static int mem_symlink(void *ctx, const char *target, const char *path, uint16_t uid, uint16_t gid)
{
    (void)ctx;
    return make_at(path, S_IFLNK | 0777, uid, gid, target);
}

static int mem_mknod(void *ctx, const char *path, mode_t mode, uint16_t uid, uint16_t gid)
{
    (void)ctx;
    return make_at(path, mode, uid, gid, NULL);
}

static int mem_setattr(void *ctx, const char *path, mode_t mode, uint16_t uid, uint16_t gid)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    if (at.n != NULL) {
        mfile_t *const f = at.n->file;
        f->mode  = (f->mode & S_IFMT) | (mode & 07777);
        f->uid   = uid;
        f->gid   = gid;
        f->ctime = time(NULL);
    }
    return out(at.why);
}

static ssize_t mem_readlink(void *ctx, const char *path, char *buf, size_t len)
{
    (void)ctx;
    enter();
    const found_t at = find(path);
    const char *const t = (at.n != NULL) ? at.n->file->target : NULL;
    const size_t  n  = (t != NULL) ? strnlen(t, len) : 0;
    memcpy(buf, (t != NULL) ? t : "", n);
    return (out((at.n == NULL) ? at.why : (t != NULL) ? 0 : EINVAL) == 0) ? (ssize_t)n : -1;
}

static const esp_vfs_dir_ops_t s_dir = {
    .stat_p      = mem_stat,
    .link_p      = mem_link,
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
    .mknod    = mem_mknod,
    .entry_ino = mem_entry_ino,
    .memory    = true,
};

void espix_fs_stat_mem(uint64_t *total, uint64_t *avail)
{
    *avail = espix_pages_room();
    *total = *avail;
    enter();
    for (const mname_t *n = s_names; n != NULL; n = n->next) {
        *total += ((uint64_t)(n->file->size + 4095) & ~4095ull) / n->file->names;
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
    if (s_lock == NULL || make(NULL, "", S_IFDIR | 0755) == NULL || make(s_names, "shm", S_IFDIR | 01777) == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no " TOP ": out of memory");
        return ESP_ERR_NO_MEM;
    }
    const espix_fs_mount_t m = { .path = TOP, .uid = ESPIX_FS_OWNER_RULE, .gid = ESPIX_FS_OWNER_RULE };
    return espix_vfs_add_mount(&m, &s_ops, s_names, ESPIX_FS_META_LOWER, &s_meta);
}
