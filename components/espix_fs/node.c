/*
 * The files in use on the filesystems espix has mounted: what Linux keeps an inode for.
 *
 * Each is open once below, however many opens there are above, and espix keeps their positions (vfs.c).
 * That is what lets an open file be renamed or removed: LittleFS and FatFs refuse, or lose track, while
 * their one open lasts, so it is closed for the moment the name changes.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <unistd.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"

#include "espix_kernel.h"
#include "espix_proc.h"

#include "espix_vfs_priv.h"

#define TAG "fs"

/* As many as there are opens (vfs.c). */
#define NODES ESPIX_FS_FD_MAX
static EXT_RAM_BSS_ATTR node_t s_nodes[NODES];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;   /* taking a free one: mounts have a lock each */

/* No such operation below; a pulled device's volume fails with EIO, as Linux's does. */
int espix_vfs_nolower(const lower_t *l)
{
    errno = l->dead ? EIO : ENOSYS;
    return -1;
}

bool espix_vfs_refuse_ro(const lower_t *l)
{
    if (l->read_only) {
        errno = EROFS;
        return true;
    }
    return false;
}

/* Where a removed file waits for its last close, at the top of its mount: there only while one does. */
static void unlinked_dir(const lower_t *l, char dir[ESPIX_PATH_MAX])
{
    snprintf(dir, ESPIX_PATH_MAX, "%s/.unlinked", l->prefix);
}

void espix_mount_lock(const lower_t *l)
{
    int *const waiting = (int *)&l->waiting;
    espix_proc_nokill_enter();
    if (__atomic_load_n(waiting, __ATOMIC_SEQ_CST) == 0 && xSemaphoreTake(l->lock, 0)) {
        return;
    }
    __atomic_add_fetch(waiting, 1, __ATOMIC_SEQ_CST);
    xSemaphoreTake(l->turn, portMAX_DELAY);
    xSemaphoreTake(l->lock, portMAX_DELAY);
    xSemaphoreGive(l->turn);
    __atomic_sub_fetch(waiting, 1, __ATOMIC_SEQ_CST);
}

bool espix_mount_enter(const lower_t *l)
{
    espix_mount_lock(l);
    if (l->used && !l->dead) {
        return true;
    }
    espix_mount_leave(l);
    errno = EIO;
    return false;
}

void espix_mount_leave(const lower_t *l)
{
    xSemaphoreGive(l->lock);
    espix_proc_nokill_leave();
}

/* FAT's names differ by more than case; it is the one that keeps neither attributes nor inodes. */
bool espix_names_fold(const lower_t *l)
{
    return l->metadata == ESPIX_FS_META_LOWER && l->meta == NULL;
}

/* Whether path is top, or lies under it. */
static bool path_within(const lower_t *l, const char *path, const char *top, size_t len)
{
    return (espix_names_fold(l) ? strncasecmp(path, top, len) : strncmp(path, top, len)) == 0 &&
           (path[len] == '\0' || path[len] == '/');
}

static char *path_alloc(size_t len)
{
    char *p = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (p == NULL) {
        errno = ENOMEM;
    }
    return p;
}

/* Calls below that must not change the errno the caller reports. */
static void lower_quiet(int (*op)(void *, const char *), const lower_t *l, const char *path)
{
    const int was = errno;
    if (op != NULL) {
        (void)op(l->ctx, path);
    }
    errno = was;
}

static bool node_on(const lower_t *l, const node_t *n)
{
    return __atomic_load_n(&n->mount, __ATOMIC_ACQUIRE) == l->id;
}

node_t *espix_node_find(const lower_t *l, const char *path)
{
    const size_t len = strlen(path);
    for (int i = 0; i < NODES; i++) {
        node_t *const n = &s_nodes[i];
        if (node_on(l, n) && path_within(l, n->path, path, len) && n->path[len] == '\0') {
            return n;
        }
    }
    return NULL;
}

/* The file open by another of its names. */
static node_t *node_by_ino(const lower_t *l, uint64_t ino)
{
    for (int i = 0; i < NODES && ino != 0; i++) {
        if (node_on(l, &s_nodes[i]) && s_nodes[i].ino == ino) {
            return &s_nodes[i];
        }
    }
    return NULL;
}

node_t *espix_node_at(const lower_t *l, const char *path, const struct stat *st)
{
    node_t *const n = espix_node_find(l, path);
    return (n == NULL && st->st_nlink > 1) ? node_by_ino(l, espix_fs_ino(st)) : n;
}

/* n opened below, by its path. Its size comes from there. */
static bool node_reopen(const lower_t *l, node_t *n, int flags, int mode)
{
    n->pos      = 0;
    n->dirty    = false;
    n->failed   = false;
    n->lower_fd = l->ops->open_p(l->ctx, n->path, flags | (n->writable ? O_RDWR : O_RDONLY), mode);
    if (n->lower_fd < 0) {
        n->lower_fd = -1;
        return false;
    }
    struct stat st = { 0 };
    if (NO_LOWER(l->ops->fstat_p) || l->ops->fstat_p(l->ctx, n->lower_fd, &st) != 0) {
        const int why = errno;
        (void)l->ops->close_p(l->ctx, n->lower_fd);
        n->lower_fd = -1;
        errno = why;
        return false;
    }
    n->size = st.st_size;
    n->ino  = espix_fs_ino(&st);
    return true;
}

static int node_shut(const lower_t *l, node_t *n)
{
    const int fd = n->lower_fd;
    n->lower_fd = -1;
    if (fd < 0) {
        errno = EIO;
        return -1;
    }
    const int r = l->ops->close_p(l->ctx, fd);
    if (n->writable) {
        espix_names_forget_file(n->path);
    }
    return r;
}

static bool node_seek(const lower_t *l, node_t *n, off_t to)
{
    if (n->pos == to) {
        return true;
    }
    n->pos = l->ops->lseek_p(l->ctx, n->lower_fd, to, SEEK_SET);
    return n->pos == to;
}

ssize_t espix_node_get(const lower_t *l, node_t *n, void *dst, size_t size, off_t from)
{
    if (from >= n->size || size == 0) {
        return 0;
    }
    if ((off_t)size > n->size - from) {
        size = (size_t)(n->size - from);
    }
    if (l->memory) {
        memset(dst, 0, size);
        return (ssize_t)size;
    }
    if (!node_seek(l, n, from)) {
        return -1;
    }
    const ssize_t got = l->ops->read_p(l->ctx, n->lower_fd, dst, size);
    n->pos = (got < 0) ? -1 : from + got;
    return got;
}

ssize_t espix_node_read(const lower_t *l, node_t *n, void *dst, size_t size, off_t from)
{
    if (from >= n->size || size == 0) {
        return 0;
    }
    size = (size_t)MIN((off_t)size, n->size - from);
    for (size_t done = 0; done < size;) {
        size_t run = size - done;
        const uint8_t *const mem = espix_pages_at(n, from + (off_t)done, &run);
        if (mem != NULL) {
            memmove((uint8_t *)dst + done, mem, run);
        } else {
            const ssize_t got = espix_node_get(l, n, (uint8_t *)dst + done, run, from + (off_t)done);
            if (got < (ssize_t)run) {
                return (got < 0 && done == 0) ? -1 : (ssize_t)done + MAX(got, 0);
            }
        }
        done += run;
    }
    return (ssize_t)size;
}

static ssize_t node_put_at(const lower_t *l, node_t *n, const void *src, size_t size, off_t at)
{
    if (!node_seek(l, n, at)) {
        return -1;
    }
    const ssize_t put = l->ops->write_p(l->ctx, n->lower_fd, src, size);
    if (put >= 0) {
        n->pos   = at + put;
        n->dirty = true;
        if (n->pos > n->size) {
            n->size = n->pos;
        }
        espix_pages_wrote(n, src, (size_t)put, at);
        espix_names_forget_file(n->path);
        return put;
    }
    /* What became of the file is the layer below's to say. */
    const int why = errno;
    n->failed = true;
    n->pos    = l->ops->lseek_p(l->ctx, n->lower_fd, 0, SEEK_END);
    if (n->pos >= 0) {
        n->size = n->pos;
    }
    espix_names_forget_file(n->path);
    errno = why;
    return -1;
}

/* Zeros from the file's end up to `to`: FAT would leave the disk's old bytes there, and lwext4 refuses to go past the end. */
static bool node_extend(const lower_t *l, node_t *n, off_t to)
{
    const size_t chunk = 4096;
    void *const zeros = heap_caps_calloc(1, chunk, MALLOC_CAP_SPIRAM);
    if (zeros == NULL) {
        errno = ENOMEM;
        return false;
    }
    bool ok = true;
    while (ok && n->size < to) {
        const off_t left = to - n->size;
        const ssize_t put = node_put_at(l, n, zeros, (left < (off_t)chunk) ? (size_t)left : chunk, n->size);
        ok = put > 0;
        if (put == 0) {
            errno = ENOSPC;
        }
    }
    free(zeros);
    return ok;
}

ssize_t espix_node_write(const lower_t *l, node_t *n, const void *src, size_t size, off_t at)
{
    if (size == 0) {
        return 0;
    }
    if (l->memory) {
        const ssize_t put = espix_pages_put_at(n, src, size, at);
        espix_mem_wrote(n);
        espix_names_forget_file(n->path);
        return put;
    }
    if (at > n->size && !node_extend(l, n, at)) {
        return -1;
    }
    return node_put_at(l, n, src, size, at);
}

bool espix_node_truncate(const lower_t *l, node_t *n, off_t len)
{
    if (l->memory) {
        espix_pages_cut(n, len, true);
        n->size = len;
        espix_mem_wrote(n);
        espix_names_forget_file(n->path);
        return true;
    }
    if (len >= n->size) {
        return len == n->size || node_extend(l, n, len);
    }
    if (NO_LOWER(l->dir->ftruncate_p)) {
        return espix_vfs_nolower(l) == 0;
    }
    if (l->dir->ftruncate_p(l->ctx, n->lower_fd, len) != 0) {
        return false;
    }
    n->size  = len;
    n->pos   = -1;
    n->dirty = true;
    espix_pages_cut(n, len, false);
    espix_names_forget_file(n->path);
    return true;
}

int espix_node_commit(const lower_t *l, node_t *n)
{
    if (NO_LOWER(l->ops->fsync_p)) {
        return espix_vfs_nolower(l);
    }
    const int r = l->ops->fsync_p(l->ctx, n->lower_fd);
    if (r == 0) {
        n->dirty = false;
    }
    espix_names_forget_file(n->path);
    return r;
}

int espix_node_sync(const lower_t *l, node_t *n)
{
    const bool flushed = espix_pages_flush(l, n, 0, INT64_MAX);
    const int  why     = errno;
    const int  r       = espix_node_commit(l, n);
    if (!flushed) {
        errno = why;
    }
    return flushed ? r : -1;
}

/* An open of a node somebody already has. */
static node_t *node_join(const lower_t *l, node_t *n, int flags)
{
    const bool wr = (flags & O_ACCMODE) != O_RDONLY;
    if (n->lower_fd < 0) {
        errno = EIO;
        return NULL;
    }
    if (wr && !n->writable) {
        (void)node_shut(l, n);
        n->writable = true;
        if (!node_reopen(l, n, 0, 0)) {
            const int why = errno;
            n->writable = false;
            (void)node_reopen(l, n, 0, 0);
            errno = why;
            return NULL;
        }
    }
    /* Synced, so the space comes back now rather than at the close. */
    if (wr && (flags & O_TRUNC) && n->size > 0 && (!espix_node_truncate(l, n, 0) || espix_node_sync(l, n) != 0)) {
        return NULL;
    }
    n->refs++;
    return n;
}

static void node_free(node_t *n)
{
    espix_locks_drop(n, NULL);
    espix_pages_drop(n);
    free(n->path);
    free(n->was);
    n->path = n->was = NULL;
    n->refs = 0;
    __atomic_store_n(&n->mount, 0, __ATOMIC_RELEASE);
}

/* The file at path, with a reference for the caller. *created when this made it. */
node_t *espix_node_open(const lower_t *l, const char *path, int flags, int mode, bool *created)
{
    *created = false;
    const bool only_new = (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);

    node_t *n = espix_node_find(l, path);
    if (n != NULL) {
        if (only_new) {
            errno = EEXIST;
            return NULL;
        }
        return node_join(l, n, flags);
    }

    struct stat st;
    const bool absent = (flags & O_CREAT) && (NO_LOWER(l->dir->stat_p) || l->dir->stat_p(l->ctx, path, &st) != 0);
    if (only_new && !absent) {
        errno = EEXIST;
        return NULL;
    }
    const bool wr = (flags & O_ACCMODE) != O_RDONLY;
    /* As Linux: an existing file opens read-only on a read-only mount. */
    if ((wr || absent) && espix_vfs_refuse_ro(l)) {
        return NULL;
    }

    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < NODES && n == NULL; i++) {
        if (s_nodes[i].mount == 0 && s_nodes[i].refs == 0) {
            n = &s_nodes[i];
            n->refs = 1;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    if (n == NULL) {
        errno = ENFILE;
        return NULL;
    }

    n->moving   = NULL;
    n->unlinked = false;
    n->writable = wr || absent;
    n->path     = path_alloc(strlen(path) + 1);
    if (n->path != NULL) {
        strcpy(n->path, path);
    }
    if (n->path == NULL || !node_reopen(l, n, absent ? O_CREAT : 0, mode)) {
        const int why = errno;
        node_free(n);
        errno = why;
        return NULL;
    }
    node_t *const other = node_by_ino(l, n->ino);
    if (other != NULL) {
        (void)node_shut(l, n);
        node_free(n);
        return node_join(l, other, flags);
    }
    if (l->memory) {
        espix_mem_take(n);
    }
    /* Emptied here: by now it is known not to be open by another name, and FAT's open ignores O_TRUNC. */
    if (wr && (flags & O_TRUNC) && n->size > 0 && !espix_node_truncate(l, n, 0)) {
        const int why = errno;
        (void)node_shut(l, n);
        node_free(n);
        errno = why;
        return NULL;
    }
    *created = absent;
    __atomic_store_n(&n->mount, l->id, __ATOMIC_RELEASE);
    return n;
}

/* One open fewer, and the file closed below with the last. A writer's data is safe once it closes. */
int espix_node_close(const lower_t *l, node_t *n, bool writer)
{
    int r = 0;
    if (--n->refs == 0) {
        if (!n->unlinked) {
            espix_pages_trim(l, n);
        }
        if (l->memory && !n->unlinked) {
            espix_mem_give(n);
        }
        r = node_shut(l, n);
        if (n->unlinked) {
            lower_quiet(l->dir->unlink_p, l, n->path);
            char dir[ESPIX_PATH_MAX];
            unlinked_dir(l, dir);
            lower_quiet(l->dir->rmdir_p, l, dir);
        }
        node_free(n);
    } else if (writer && n->failed) {
        /* The close below reports what was lost, and the file starts again from what was kept. */
        r = node_shut(l, n);
        const int why = errno;
        (void)node_reopen(l, n, 0, 0);
        errno = why;
    } else if (writer && n->dirty) {
        r = espix_node_sync(l, n);
    }
    return r;
}

/*
 * POSIX's rename replaces what is at dst, which ext and FAT refuse with EEXIST: a file by a file, an
 * empty directory by a directory. The same file under both names is left alone, as POSIX says; on FAT,
 * which has no inode numbers, two names equal but for case may be one file, so that stays refused.
 */
static int rename_over(const lower_t *l, const char *src, const char *dst)
{
    struct stat ss, ds;
    if (NO_LOWER(l->dir->stat_p) || l->dir->stat_p(l->ctx, src, &ss) != 0 ||
        l->dir->stat_p(l->ctx, dst, &ds) != 0) {
        errno = EEXIST;
        return -1;
    }
    if (espix_fs_ino(&ss) != 0 && espix_fs_ino(&ss) == espix_fs_ino(&ds)) {
        return 0;
    }
    if (espix_fs_ino(&ss) == 0 && strcasecmp(src, dst) == 0) {
        errno = EEXIST;
        return -1;
    }
    if (S_ISDIR(ss.st_mode) != S_ISDIR(ds.st_mode)) {
        errno = S_ISDIR(ds.st_mode) ? EISDIR : ENOTDIR;
        return -1;
    }
    int (*const drop)(void *, const char *) = S_ISDIR(ds.st_mode) ? l->dir->rmdir_p : l->dir->unlink_p;
    if (NO_LOWER(drop) || drop(l->ctx, dst) != 0) {
        return -1;
    }
    return l->dir->rename_p(l->ctx, src, dst);
}

static int rename_below(const lower_t *l, const char *src, const char *dst)
{
    const int r = l->dir->rename_p(l->ctx, src, dst);
    return (r != 0 && errno == EEXIST) ? rename_over(l, src, dst) : r;
}

/*
 * Rename below with nothing open there: LittleFS and FatFs keep an open file's place in its directory.
 * Each file at or under `from` is closed, and opened again by its new name.
 */
static int node_move(const lower_t *l, const char *from, const char *to)
{
    const size_t len = strlen(from);
    bool ok = true;

    for (int i = 0; i < NODES && ok; i++) {
        node_t *const n = &s_nodes[i];
        if (node_on(l, n) && path_within(l, n->path, from, len)) {
            const size_t size = strlen(to) + strlen(n->path + len) + 1;
            n->moving = path_alloc(size);
            ok = n->moving != NULL;
            if (ok) {
                snprintf(n->moving, size, "%s%s", to, n->path + len);
            }
        }
    }
    for (int i = 0; i < NODES && ok; i++) {
        if (node_on(l, &s_nodes[i]) && s_nodes[i].moving != NULL) {
            (void)node_shut(l, &s_nodes[i]);
        }
    }
    const int r   = ok ? rename_below(l, from, to) : -1;
    const int why = errno;
    for (int i = 0; i < NODES; i++) {
        node_t *const n = &s_nodes[i];
        if (!node_on(l, n) || n->moving == NULL) {
            continue;
        }
        char *const unused = (r == 0) ? n->path : n->moving;
        if (r == 0) {
            n->path = n->moving;
        }
        n->moving = NULL;
        free(unused);
        if (ok && !node_reopen(l, n, 0, 0)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: cannot be opened again after a rename: errno %d", n->path, errno);
        }
    }
    errno = why;
    return r;
}

/* Remove a file that is open: its name goes now, the file with its last close. As NFS does it. */
int espix_node_unlink(const lower_t *l, node_t *n)
{
    static uint32_t s_seq;
    char dir[ESPIX_PATH_MAX], to[ESPIX_PATH_MAX], from[ESPIX_PATH_MAX];

    unlinked_dir(l, dir);
    if (snprintf(to, sizeof(to), "%s/%u", dir, (unsigned)__atomic_fetch_add(&s_seq, 1, __ATOMIC_RELAXED)) >= (int)sizeof(to)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strlcpy(from, n->path, sizeof(from));
    if (NO_LOWER(l->dir->mkdir_p) || NO_LOWER(l->dir->rename_p)) {
        return espix_vfs_nolower(l);
    }
    if (l->dir->mkdir_p(l->ctx, dir, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    if (node_move(l, from, to) != 0) {
        lower_quiet(l->dir->rmdir_p, l, dir);
        return -1;
    }
    n->unlinked = true;
    n->was      = path_alloc(strlen(from) + 1);
    if (n->was != NULL) {
        strcpy(n->was, from);
    }
    return 0;
}

/* What a crash left there, removed as its files' last close would have. */
void espix_node_clear_unlinked(const lower_t *l)
{
    char dir[ESPIX_PATH_MAX], path[ESPIX_PATH_MAX];
    unlinked_dir(l, dir);
    if (NO_LOWER(l->dir->opendir_p) || NO_LOWER(l->dir->unlink_p) || NO_LOWER(l->dir->rmdir_p)) {
        return;
    }
    for (;;) {
        DIR *const d = l->dir->opendir_p(l->ctx, dir);
        if (d == NULL) {
            return;
        }
        const struct dirent *e;
        do {
            e = l->dir->readdir_p(l->ctx, d);
        } while (e != NULL && e->d_name[0] == '.');
        const bool any = e != NULL && snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) < (int)sizeof(path);
        (void)l->dir->closedir_p(l->ctx, d);
        if (!any || l->dir->unlink_p(l->ctx, path) != 0) {
            break;
        }
    }
    (void)l->dir->rmdir_p(l->ctx, dir);
}

/* A file open at dst goes on for its holders, as on Linux. A power cut between the two renames leaves src, and no dst. */
int espix_node_rename(const lower_t *l, const char *src, const char *dst)
{
    node_t *const held = espix_node_find(l, dst);
    if (held == NULL || held == espix_node_find(l, src)) {
        return node_move(l, src, dst);
    }
    /* Before dst goes: src must be there, a file, and not dst by another name. */
    struct stat st;
    if (l->dir->stat_p(l->ctx, src, &st) != 0) {
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    if (held->ino != 0 && espix_fs_ino(&st) == held->ino) {
        return 0;
    }
    if (espix_node_unlink(l, held) != 0) {
        return -1;
    }
    const int r = node_move(l, src, dst);
    if (r != 0) {
        const int why = errno;
        char from[ESPIX_PATH_MAX];
        strlcpy(from, held->path, sizeof(from));
        if (node_move(l, from, dst) == 0) {
            held->unlinked = false;
            free(held->was);
            held->was = NULL;
        }
        errno = why;
    }
    return r;
}

void espix_node_drop(node_t *n)
{
    if (--n->refs == 0) {
        node_free(n);
    }
}

void espix_node_sync_all(const lower_t *l)
{
    for (int i = 0; i < NODES; i++) {
        node_t *const n = &s_nodes[i];
        if (node_on(l, n) && n->lower_fd >= 0) {
            (void)espix_pages_flush(l, n, 0, INT64_MAX);
            if (n->dirty) {
                (void)espix_node_commit(l, n);
            }
        }
    }
}

bool espix_node_any(const lower_t *l)
{
    for (int i = 0; i < NODES; i++) {
        if (node_on(l, &s_nodes[i])) {
            return true;
        }
    }
    return false;
}
