/*
 * FAT, mounted under espix's VFS.
 *
 * Why this file exists
 * --------------------
 * Stage 2 of the USB work: a stick enumerates, and now it mounts, without ever
 * leaving espix's namespace. Why FatFs cannot simply be registered is in
 * tools/patch-fatfs.py -- in short, an ESP-IDF FatFs mount always ends in
 * esp_vfs_register_fs(), so the filesystem would be reachable at that prefix
 * with espix's permission check skipped, and the ops that would let espix drive
 * it directly are file-scope static.
 *
 * What that costs is translation, and it is all this file is: one shim per op,
 * because IDF's ops were written for a caller that let esp_vfs strip the mount
 * prefix and for a context esp_vfs_fat_register() made. A shim strips the prefix
 * from the paths that carry one and hands IDF its own context back.
 *
 * Three policies here are deliberate, and two of them differ from IDF's:
 *
 *   * Nothing here formats. esp_vfs_fat_*_mount() will f_mkfs() a volume that
 *     does not look like FAT, when asked to. A stick somebody plugged in to read
 *     must never come back empty, so a failure to mount is reported as one --
 *     with the FRESULT named, since "no FAT filesystem" and "drive not ready"
 *     are very different news.
 *   * The block device belongs to the caller. This never releases the handle it
 *     is given: a whole disk and a partition view are both mountable, and only
 *     the caller knows which it made.
 *   * Unmounting is refused while anything is still open on the mount; see
 *     espix_vfs_del_mount(). Then it releases in dependencies' order: the volume
 *     (FatFs), then the diskio, then the context, because FatFs is the only
 *     holder of the diskio and the context is the only holder of FatFs.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/lock.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"

#include "esp_heap_caps.h"
#include "esp_vfs_ops.h"

#include "diskio_bdl.h"
#include "diskio_impl.h"
#include "vfs_fat_internal.h"

#include "espix_fs.h"
#include "espix_kernel.h"

#include "espix_fs_priv.h"

#define TAG "fatfs"

/* Open files per volume. Five is FatFs's own default for FIL capacity. */
#define FAT_MAX_FILES 5

/*
 * One mount. Handed to espix_vfs_add_mount() as the ops' context, so a shim gets
 * its own record back as `ctx` and needs no lookup -- and so the prefix cannot
 * be confused with another mount's.
 */
typedef struct {
    void                   *fat_ctx;   /* vfs_fat_ctx_t; opaque outside IDF */
    const esp_vfs_fs_ops_t *ops;       /* IDF's tables, driven through */
    FATFS                  *fs;
    BYTE                    pdrv;
    char                    drive[3];  /* "0:" */
    char                    prefix[ESPIX_FS_PREFIX_MAX];
    size_t                  len;
    bool                    used;
    /* Everything on the volume, because FatFs keeps no owner of its own. */
    uint16_t                owner_uid;
    uint16_t                owner_gid;
    /* The open files' names, by FatFs descriptor. `lock` makes an open, an unlink or a rename one step. */
    char                   *open[FAT_MAX_FILES];
    _lock_t                 lock;
} fat_mount_t;

static fat_mount_t s_mounts[ESPIX_FS_MAX_MOUNTS];

/* Reserving a slot touches no I/O, so the same handful-of-instructions rule as
 * vfs.c applies: a critical section, not a mutex. */
static portMUX_TYPE s_fat_lock = portMUX_INITIALIZER_UNLOCKED;

static fat_mount_t *slot_reserve(const char *prefix)
{
    const size_t len = strlen(prefix);

    portENTER_CRITICAL(&s_fat_lock);
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used) {
            continue;
        }
        s_mounts[i].used = true;
        s_mounts[i].len  = len;
        strlcpy(s_mounts[i].prefix, prefix, sizeof(s_mounts[i].prefix));
        portEXIT_CRITICAL(&s_fat_lock);
        return &s_mounts[i];
    }
    portEXIT_CRITICAL(&s_fat_lock);
    return NULL;
}

static void slot_release(fat_mount_t *m)
{
    /* A pulled disk's files are never closed here. */
    for (int i = 0; i < FAT_MAX_FILES; i++) {
        free(m->open[i]);
        m->open[i] = NULL;
    }
    portENTER_CRITICAL(&s_fat_lock);
    m->used = false;
    m->len  = 0;
    m->prefix[0] = '\0';
    portEXIT_CRITICAL(&s_fat_lock);
}

static fat_mount_t *slot_find(const char *prefix)
{
    fat_mount_t *found = NULL;

    portENTER_CRITICAL(&s_fat_lock);
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, prefix) == 0) {
            found = &s_mounts[i];
            break;
        }
    }
    portEXIT_CRITICAL(&s_fat_lock);
    return found;
}

/*
 * What espix calls "/mnt/dir/file" is what FatFs calls "/dir/file": espix routes
 * by prefix and calls the driver directly, so the stripping esp_vfs would have
 * done never happened. The mount point itself is FatFs's root, not an empty
 * name.
 */
static const char *fat_relative(const fat_mount_t *m, const char *path)
{
    const char *rest = path + m->len;
    return (*rest == '\0') ? "/" : rest;
}

/* The FRESULTs worth telling apart in a message; the rest share one name. */
static const char *fresult_name(FRESULT fr)
{
    switch (fr) {
    case FR_OK:                  return "ok";
    case FR_DISK_ERR:            return "disk error";
    case FR_INT_ERR:             return "internal error";
    case FR_NOT_READY:           return "drive not ready";
    case FR_NO_FILE:             return "no such file";
    case FR_NO_PATH:             return "no such path";
    case FR_INVALID_NAME:        return "invalid name";
    case FR_DENIED:              return "denied";
    case FR_EXIST:               return "already exists";
    case FR_WRITE_PROTECTED:     return "write protected";
    case FR_NOT_ENABLED:         return "volume not mounted";
    case FR_NO_FILESYSTEM:       return "not a FAT filesystem";
    case FR_TOO_MANY_OPEN_FILES: return "too many open files";
    case FR_NOT_ENOUGH_CORE:     return "out of memory";
    case FR_LOCKED:              return "volume is locked";
    default:                     return "unhandled error";
    }
}
/* ------------------------------------------------------------------ */
/* The shims                                                           */
/* ------------------------------------------------------------------ */

/*
 * Paths carry the mount prefix and have to lose it; fds and directory handles
 * carry none, and only need IDF's own context back. The second kind is a
 * one-liner each, which is the honest price of driving IDF's tables directly --
 * see the top of this file.
 */

/* Declared here rather than in IDF header: espix patches the definition in
 * vfs_fat.c, and this is the only caller. See tools/patch-fatfs.py. */
extern bool vfs_fat_last_entry_info(FILINFO *out);

bool espix_fs_last_entry(espix_fs_entry_info_t *out)
{
    FILINFO fi;

    if (out == NULL || !vfs_fat_last_entry_info(&fi)) {
        return false;
    }
    out->size = fi.fsize;
    out->date = fi.fdate;
    out->time = fi.ftime;
    out->attr = fi.fattrib;
    return true;
}

static int fat_open(void *ctx, const char *path, int flags, int mode)
{
    fat_mount_t *m    = ctx;
    const char  *rel  = fat_relative(m, path);
    const size_t len  = strlen(rel) + 1;
    char        *name = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (name == NULL) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(name, rel, len);

    _lock_acquire(&m->lock);
    const int fd = m->ops->open_p(m->fat_ctx, rel, flags, mode);
    if (fd >= 0) {
        m->open[fd] = name;
    }
    _lock_release(&m->lock);
    if (fd < 0) {
        free(name);
    }
    return fd;
}

/*
 * FatFs frees or moves an open file's directory entry and clusters under whoever holds it. Refuse, for
 * the file or for a directory above it. Called with the lock held.
 */
static bool fat_held(const fat_mount_t *m, const char *rel)
{
    const size_t len = strlen(rel);
    for (int i = 0; i < FAT_MAX_FILES; i++) {
        const char *o = m->open[i];
        if (o != NULL && strncasecmp(o, rel, len) == 0 && (o[len] == '\0' || o[len] == '/')) {
            errno = EBUSY;
            return true;
        }
    }
    return false;
}

/*
 * The one thing FatFs does not report is who owns what, and it has no owner to
 * report: on a volume that keeps none, everything belongs to whoever mounted it.
 * Filling it here is what makes stat(), the access check and a listing agree --
 * and it is why META_LOWER is the honest class for a FAT mount, since the lower
 * stat now says everything there is to say.
 */
static void fat_owner(const fat_mount_t *m, struct stat *st)
{
    st->st_uid = m->owner_uid;
    st->st_gid = m->owner_gid;
}

static int fat_stat(void *ctx, const char *path, struct stat *st)
{
    fat_mount_t *m = ctx;
    const int r = m->ops->dir->stat_p(m->fat_ctx, fat_relative(m, path), st);

    if (r == 0) {
        fat_owner(m, st);
    }
    return r;
}

static int fat_unlink(void *ctx, const char *path)
{
    fat_mount_t *m   = ctx;
    const char  *rel = fat_relative(m, path);

    _lock_acquire(&m->lock);
    const int r = fat_held(m, rel) ? -1 : m->ops->dir->unlink_p(m->fat_ctx, rel);
    _lock_release(&m->lock);
    return r;
}

static int fat_rename(void *ctx, const char *src, const char *dst)
{
    fat_mount_t *m    = ctx;
    const char  *from = fat_relative(m, src);

    _lock_acquire(&m->lock);
    const int r = fat_held(m, from) ? -1 : m->ops->dir->rename_p(m->fat_ctx, from, fat_relative(m, dst));
    _lock_release(&m->lock);
    return r;
}

static DIR *fat_opendir(void *ctx, const char *name)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->opendir_p(m->fat_ctx, fat_relative(m, name));
}

static int fat_mkdir(void *ctx, const char *name, mode_t mode)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->mkdir_p(m->fat_ctx, fat_relative(m, name), mode);
}

static int fat_rmdir(void *ctx, const char *name)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->rmdir_p(m->fat_ctx, fat_relative(m, name));
}

static int fat_truncate(void *ctx, const char *path, off_t length)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->truncate_p(m->fat_ctx, fat_relative(m, path), length);
}

static int fat_utime(void *ctx, const char *path, const struct utimbuf *times)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->utime_p(m->fat_ctx, fat_relative(m, path), times);
}

static int fat_close(void *ctx, int fd)
{
    fat_mount_t *m = ctx;

    _lock_acquire(&m->lock);
    const int r = m->ops->close_p(m->fat_ctx, fd);
    char *name = NULL;
    if (fd >= 0 && fd < FAT_MAX_FILES) {
        name        = m->open[fd];
        m->open[fd] = NULL;
    }
    _lock_release(&m->lock);
    free(name);
    return r;
}

static ssize_t fat_read(void *ctx, int fd, void *dst, size_t size)
{
    fat_mount_t *m = ctx;
    return m->ops->read_p(m->fat_ctx, fd, dst, size);
}

static ssize_t fat_write(void *ctx, int fd, const void *data, size_t size)
{
    fat_mount_t *m = ctx;
    const ssize_t n = m->ops->write_p(m->fat_ctx, fd, data, size);

    /*
     * A short write is reported as a count rather than a failure, all the way up
     * from FatFs, and a caller that ignores the count loses the rest of the
     * buffer without a word. That is one of the ways a copy arrives empty with
     * nothing said, so it gets a line of its own instead of the benefit of the
     * doubt.
     */
    if (n >= 0 && (size_t)n != size) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "short write: %d of %u bytes",
                   (int)n, (unsigned)size);
    }
    return n;
}

static ssize_t fat_pread(void *ctx, int fd, void *dst, size_t size, off_t off)
{
    fat_mount_t *m = ctx;
    return m->ops->pread_p(m->fat_ctx, fd, dst, size, off);
}

static ssize_t fat_pwrite(void *ctx, int fd, const void *src, size_t size,
                          off_t off)
{
    fat_mount_t *m = ctx;
    return m->ops->pwrite_p(m->fat_ctx, fd, src, size, off);
}

static off_t fat_lseek(void *ctx, int fd, off_t off, int mode)
{
    fat_mount_t *m = ctx;
    return m->ops->lseek_p(m->fat_ctx, fd, off, mode);
}

static int fat_fstat(void *ctx, int fd, struct stat *st)
{
    fat_mount_t *m = ctx;
    const int r = m->ops->fstat_p(m->fat_ctx, fd, st);

    if (r == 0) {
        fat_owner(m, st);
    }
    return r;
}

static int fat_fcntl(void *ctx, int fd, int cmd, int arg)
{
    fat_mount_t *m = ctx;
    return m->ops->fcntl_p(m->fat_ctx, fd, cmd, arg);
}

static int fat_fsync(void *ctx, int fd)
{
    fat_mount_t *m = ctx;
    return m->ops->fsync_p(m->fat_ctx, fd);
}

static int fat_ftruncate(void *ctx, int fd, off_t length)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->ftruncate_p(m->fat_ctx, fd, length);
}

static struct dirent *fat_readdir(void *ctx, DIR *pdir)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->readdir_p(m->fat_ctx, pdir);
}

static int fat_readdir_r(void *ctx, DIR *pdir, struct dirent *entry,
                         struct dirent **out)
{
    fat_mount_t *m = ctx;
    /*
     * Through readdir_p, not readdir_r_p, and that is the whole point.
     *
     * IDF's FAT VFS caches the FILINFO of the entry readdir just returned and
     * consumes it in the next stat() of that path -- so an entry that is read
     * and then statted, which is exactly what a listing does, costs no
     * directory walk at all. The cache is filled in vfs_fat_readdir() only, and
     * readdir_r goes straight to f_readdir, so this going to the _r form threw
     * it away: every stat re-walked the directory, a listing of N entries did N
     * walks, and 500 of them took 31 seconds where one walk takes one.
     */
    errno = 0;
    struct dirent *e = m->ops->dir->readdir_p(m->fat_ctx, pdir);
    if (e == NULL) {
        *out = NULL;
        return errno;               /* 0 at the end of the directory */
    }
    *entry = *e;
    *out = entry;
    return 0;
}

static long fat_telldir(void *ctx, DIR *pdir)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->telldir_p(m->fat_ctx, pdir);
}

static void fat_seekdir(void *ctx, DIR *pdir, long offset)
{
    fat_mount_t *m = ctx;
    m->ops->dir->seekdir_p(m->fat_ctx, pdir, offset);
}

static int fat_closedir(void *ctx, DIR *pdir)
{
    fat_mount_t *m = ctx;
    return m->ops->dir->closedir_p(m->fat_ctx, pdir);
}

/*
 * espix's table. `link_p` and `access_p` stay NULL, mirroring the root: FatFs
 * has no links, and an `access` that suddenly worked would change behaviour
 * nothing asked to change. Everything else is a shim above.
 */
static const esp_vfs_dir_ops_t s_fat_dir = {
    .stat_p      = &fat_stat,
    .link_p      = NULL,
    .unlink_p    = &fat_unlink,
    .rename_p    = &fat_rename,
    .opendir_p   = &fat_opendir,
    .readdir_p   = &fat_readdir,
    .readdir_r_p = &fat_readdir_r,
    .telldir_p   = &fat_telldir,
    .seekdir_p   = &fat_seekdir,
    .closedir_p  = &fat_closedir,
    .mkdir_p     = &fat_mkdir,
    .rmdir_p     = &fat_rmdir,
    .access_p    = NULL,
    .truncate_p  = &fat_truncate,
    .ftruncate_p = &fat_ftruncate,
    .utime_p     = &fat_utime,
};

static const esp_vfs_fs_ops_t s_fat_ops = {
    .write_p  = &fat_write,
    .lseek_p  = &fat_lseek,
    .read_p   = &fat_read,
    .pread_p  = &fat_pread,
    .pwrite_p = &fat_pwrite,
    .open_p   = &fat_open,
    .close_p  = &fat_close,
    .fstat_p  = &fat_fstat,
    .fcntl_p  = &fat_fcntl,
    .fsync_p  = &fat_fsync,
    .dir      = &s_fat_dir,
};

/* ------------------------------------------------------------------ */
/* Public                                                              */
/* ------------------------------------------------------------------ */

esp_err_t espix_fs_mount_fat(const char *path, esp_blockdev_handle_t dev,
                             uint16_t owner_uid, uint16_t owner_gid)
{
    if (path == NULL || dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Ahead of the driver: a device that reads as empty is a different complaint
     * from a volume that is not FAT, and worth saying so before mounting. */
    if (dev->geometry.disk_size == 0) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: the device reports no size",
                   path);
        return ESP_ERR_INVALID_ARG;
    }

    fat_mount_t *m = slot_reserve(path);
    if (m == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no free mount slot", path);
        return ESP_ERR_NO_MEM;
    }

    BYTE pdrv = 0xFF;
    esp_err_t err = ff_diskio_get_drive(&pdrv);
    if (err != ESP_OK) {
        /*
         * Every FatFs volume is in use. That has to leave here as something
         * other than what the diskio layer returned: ESP_ERR_NOT_FOUND is also
         * what "this is not a FAT filesystem" means by the time a caller sees
         * it, and blaming the filesystem for a volume limit is the kind of
         * message that costs somebody an hour. IDF's own vfs_fat_bdl.c makes the
         * same translation, to the same code.
         */
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no free volume (FF_VOLUMES is %d)",
                   path, FF_VOLUMES);
        err = ESP_ERR_NO_MEM;
        goto fail_slot;
    }
    err = ff_diskio_register_bdl(pdrv, dev);
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: cannot bind the device: %s",
                   path, esp_err_to_name(err));
        goto fail_slot;
    }
    m->pdrv      = pdrv;
    m->owner_uid = owner_uid;
    m->owner_gid = owner_gid;
    /* Built the way IDF builds it: a drive number is one digit because FatFs
     * numbers volumes from "0:", and ff_diskio_get_drive() fails rather than
     * handing out a bigger one. */
    m->drive[0] = (char)('0' + pdrv);
    m->drive[1] = ':';
    m->drive[2] = '\0';

    /*
     * base_path is bookkeeping: the patched context never strips it, because
     * this file already has by the time IDF sees a path. It is the mount point
     * so that a log line from IDF names the right volume.
     */
    const esp_vfs_fat_conf_t conf = {
        .base_path = (char *)path,
        .fat_drive = m->drive,
        .max_files = FAT_MAX_FILES,
    };
    err = esp_vfs_fat_ctx_create(&conf, &m->fs, &m->fat_ctx);
    if (err != ESP_OK) {
        goto fail_diskio;
    }

    /* opt = 1: mount now and answer through the return value, which is how a
     * volume that is not FAT gets named instead of formatted. */
    const FRESULT fr = f_mount(m->fs, m->drive, 1);
    if (fr != FR_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: %s", path, fresult_name(fr));
        /* A failed mount can still have registered the volume with FatFs; drop
         * it, or the drive slot stays taken until the next registration. */
        f_mount(NULL, m->drive, 0);
        err = (fr == FR_NO_FILESYSTEM || fr == FR_NO_FILE)
                  ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        goto fail_ctx;
    }

    m->ops = esp_vfs_fat_get_ops();

    /* Published last: until this returns, no path can reach the mount. FatFs
     * keeps no modes or owners, so what it holds is owned by whoever mounted it
     * -- which is what META_LOWER says, and what fat_stat() fills in from this
     * mount owner, since IDF's own stat leaves both fields zero. It was
     * META_NONE, which sent every
     * path here through the rule matcher instead: a per-path, per-rule, per-
     * component match to arrive at the answer the mount already holds. That was
     * 68ms per entry, so ls -l over 500 entries took 34 seconds where plain ls
     * takes two -- and NFS paid the same on every lookup. FAT has no per-path
     * attributes to match; the rules are for the rootfs, which espix owns. */
    err = espix_vfs_add_mount(path, &s_fat_ops, m, ESPIX_FS_META_LOWER, NULL,
                              owner_uid, owner_gid);
    if (err != ESP_OK) {
        f_mount(NULL, m->drive, 0);
        goto fail_ctx;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "mounted %s at %s", m->drive, path);
    return ESP_OK;

fail_ctx:
    esp_vfs_fat_ctx_free(m->fat_ctx);
    m->fat_ctx = NULL;
    m->fs      = NULL;
fail_diskio:
    ff_diskio_unregister(m->pdrv);
fail_slot:
    slot_release(m);
    return err;
}

/*
 * How much of a mounted FAT volume is left.
 *
 * The arithmetic is ESP-IDF's esp_vfs_fat_info()'s, and cannot be that function
 * because it looks its mount up by base path -- which espix never registers, for
 * the reason the file header gives. f_getfree() answers in clusters and the
 * sector size lives in the FATFS it hands back.
 *
 * A volume whose device has been pulled answers with an error rather than
 * numbers: its mount is marked dead (see vfs.c), and f_getfree on it would be a
 * call into a file system holding a freed block device.
 */
esp_err_t espix_fs_stat_fat(const char *path, uint64_t *total,
                            uint64_t *free_bytes)
{
    if (path == NULL || total == NULL || free_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    fat_mount_t *m = slot_find(path);
    if (m == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    /*
     * A volume whose device has gone is not asked, even though its slot is still
     * here: after a pull while a file was open, the unmount is refused, the mount
     * stays -- marked dead, refusing everything -- and f_getfree() on it would
     * read through a block device espix_usb has already released. The comment
     * above promises an error for a pulled volume; this is what makes it true.
     */
    if (espix_vfs_mount_dead(path)) {
        return ESP_ERR_INVALID_STATE;
    }

    DWORD  free_clusters = 0;
    FATFS *fs            = NULL;

    const FRESULT fr = f_getfree(m->drive, &free_clusters, &fs);
    if (fr != FR_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: free space: %s", path,
                   fresult_name(fr));
        return (fr == FR_NOT_READY) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }

    WORD sector_size = FF_MIN_SS;
#if FF_MAX_SS != FF_MIN_SS
    sector_size = fs->ssize;
#endif

    const uint64_t cluster_bytes = (uint64_t)fs->csize * sector_size;

    *total      = ((uint64_t)(fs->n_fatent - 2)) * cluster_bytes;
    *free_bytes = ((uint64_t)free_clusters) * cluster_bytes;

    return ESP_OK;
}

esp_err_t espix_fs_unmount_fat(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    fat_mount_t *m = slot_find(path);
    if (m == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    /*
     * Removed from the namespace first, and refused while a file or directory
     * is still open on it -- the volume does not come out from under a reader.
     * See espix_vfs_del_mount().
     */
    const esp_err_t err = espix_vfs_del_mount(path);
    if (err != ESP_OK) {
        return err;
    }

    /* f_mount(NULL) only forgets the volume; a pulled one's I/O would fail anyway. */
    const FRESULT fr = f_mount(NULL, m->drive, 0);
    if (fr != FR_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: unmounting the volume: %s",
                   path, fresult_name(fr));
    }

    ff_diskio_unregister(m->pdrv);
    esp_vfs_fat_ctx_free(m->fat_ctx);
    m->fat_ctx = NULL;
    m->fs      = NULL;
    m->ops     = NULL;
    slot_release(m);

    espix_klog(ESPIX_KLOG_INFO, TAG, "unmounted %s", path);
    return ESP_OK;
}

