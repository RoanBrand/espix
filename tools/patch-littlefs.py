#!/usr/bin/env python3
"""
Add a custom-attribute API and a mount-only entry point to the downloaded
joltwallet/littlefs, and make it report errors as Linux does.

The error edits (ERROR_EDITS, and the mount's two):
  - a mount that fails says why in errno; a partition smaller than its
    filesystem refuses the mount instead of asserting in lfs_fs_grow;
  - creating a file on a full disk is ENOSPC, not ENAMETOOLONG;
  - an open whose commit fails returns the error, not an fd;
  - a write that runs out of space keeps what it accepted, as a short write;
  - close() reports data it could not keep, instead of returning 0;
  - a usage count littlefs could not compute is an error, not a full disk;
  - a full disk is ENOSPC to the caller, not an error logged per write;
  - fstat() answers from the open file: no walk of its path, and its size now
    rather than at the last commit.

Why this exists
---------------
LittleFS carries POSIX-style metadata in user attributes -- `lfs_setattr`,
`lfs_getattr`, `lfs_removeattr` are public API and the ESP port already uses one
('t') to store mtime. But the port never exposes the `lfs_t *` those need:
`_efs[]` is file-scope static, every lookup is static, and `littlefs_api.h` sits
under PRIV_INCLUDE_DIRS. ESP-IDF's VFS cannot route around it either, having no
chmod or attribute concept in `esp_vfs_fs_ops_t`.

So espix would have no way to put a file's mode on the file. Three of the four
additions fix that, modelled directly on the port's own mtime helpers
(esp_littlefs_update_mtime_attr / esp_littlefs_get_mtime_attr), taking the same
lock and the same label lookup.

The fourth is esp_littlefs_mount(). esp_vfs_littlefs_register() both mounts the
filesystem and registers it at a base path, and espix needs the first without
the second: it registers its *own* VFS as the root -- which is where a
permission check belongs, the same place Linux and NuttX put theirs -- and calls
this driver through the returned ops. Were littlefs also published at a path,
that path would address the filesystem with espix's checks bypassed.

This is the least clean option available, and it is chosen deliberately over the
alternatives rather than for want of them: the component is on the registry and
has no fork exposing attributes, vendoring it would mean owning a 92KB file, and
a git-source dependency would mean maintaining a public fork. Patching what the
component manager downloaded keeps `managed_components/` untracked and the
manifest honest, at the cost of mutating a tree the build system considers
read-only.

The exit is `tools/esp_littlefs-attrs.patch`, the same change as a git patch
ready to send upstream. When it lands, delete this script, that patch, and the
execute_process() hook in CMakeLists.txt, and bump the version.

Failure policy
--------------
Loud, never silent. A version this was not written against, or an anchor that
moved, stops the build with a message saying so -- because skipping quietly
would surface as an undefined-reference error pointing at espix rather than at
the real cause.
"""

import re
import sys
from pathlib import Path

EXPECTED_VERSION = "1.23.4"
COMPONENT = "joltwallet__littlefs"
# Each insertion is guarded by a symbol unique to *it*, not one flag per file.
# A single shared marker breaks the moment one file takes two insertions: the
# second sees the first's symbol and skips, silently, which is exactly what it
# did on the first clean-fetch test of the mount addition.
MARK_INCLUDE = "esp_vfs_ops.h"
MARK_ATTRS   = "esp_littlefs_setattr"
# Not "esp_littlefs_mount": that is a substring of the port's pre-existing
# esp_littlefs_mounted(), so it matches before anything has been added and the
# insertion skips itself. The open paren is what distinguishes them.
MARK_MOUNT   = "esp_littlefs_mount("

HEADER_ANCHOR = '#ifdef __cplusplus\n} // extern "C"\n#endif'

# The mount-only entry point names esp_vfs_fs_ops_t, so the public header has to
# be able to see it. Added by its own anchor rather than inside the block below,
# because an #include nested in `extern "C" {` is the kind of thing that works
# until someone compiles the header from C++.
INCLUDE_ANCHOR = '#include "esp_partition.h"'

INCLUDE_ADDITION = '''#include "esp_partition.h"
#include "esp_vfs_ops.h"   /* for esp_littlefs_mount()'s esp_vfs_fs_ops_t */'''

SOURCE_ANCHOR = (
    "esp_err_t esp_littlefs_info(const char* partition_label, "
    "size_t *total_bytes, size_t *used_bytes){"
)

# Anchored on the definition (brace, not semicolon) so it does not match the
# header. Must come after `static esp_vfs_fs_ops_t s_vfs_littlefs` is defined,
# which this does; esp_littlefs_init() is forward-declared at the top.
MOUNT_ANCHOR = ("esp_err_t esp_vfs_littlefs_register"
                "(const esp_vfs_littlefs_conf_t * conf)\n{")

MOUNT_ADDITION = '''esp_err_t esp_littlefs_mount(const esp_vfs_littlefs_conf_t *conf,
                             const esp_vfs_fs_ops_t **out_ops, void **out_ctx)
{
    int index;

    if (conf == NULL || out_ops == NULL || out_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = esp_littlefs_init(conf, &index);
    if (err != ESP_OK) {
        const int why = errno;
        ESP_LOGE(ESP_LITTLEFS_TAG, "Failed to initialize LittleFS");
        errno = why;
        return err;
    }

    /* Recorded for F_GETPATH, not registered. Unlike
     * esp_vfs_littlefs_register() this tolerates a NULL base path, there being
     * no base path to register. */
    if (conf->base_path != NULL) {
        strlcat(_efs[index]->base_path, conf->base_path, ESP_VFS_PATH_MAX + 1);
    }

    *out_ops = &s_vfs_littlefs;
    *out_ctx = _efs[index];
    return ESP_OK;
}

'''

HEADER_ADDITION = '''
/**
 * @brief Set a LittleFS custom (user) attribute on a file or directory.
 *
 * Attributes are identified by an 8-bit type and are stored in the entry's
 * metadata, which means LittleFS moves them with the file on rename and drops
 * them with it on delete. Type 't' is used internally for mtime.
 *
 * @param partition_label  Label of the mounted partition, or NULL for the first
 *                         partition with subtype "littlefs".
 * @param path             Path relative to the mount point.
 * @param type             Attribute type, 0x00-0xff.
 * @param buf              Attribute value.
 * @param size             Bytes of `buf`, at most LFS_ATTR_MAX.
 *
 * @return ESP_OK, ESP_ERR_NOT_FOUND if the partition is not mounted, or
 *         ESP_FAIL if LittleFS rejected the write.
 */
esp_err_t esp_littlefs_setattr(const char *partition_label, const char *path,
                               uint8_t type, const void *buf, size_t size);

/**
 * @brief Read a LittleFS custom (user) attribute.
 *
 * A stored attribute shorter than `size` is zero-padded; one longer is
 * truncated. `out_size`, when non-NULL, receives the size actually stored,
 * which may exceed `size`.
 *
 * @return ESP_OK, ESP_ERR_NOT_FOUND if the partition is not mounted or the
 *         attribute does not exist, or ESP_FAIL on any other error.
 */
esp_err_t esp_littlefs_getattr(const char *partition_label, const char *path,
                               uint8_t type, void *buf, size_t size,
                               size_t *out_size);

/**
 * @brief Remove a LittleFS custom (user) attribute. Absent is not an error.
 */
esp_err_t esp_littlefs_removeattr(const char *partition_label, const char *path,
                                  uint8_t type);

/**
 * @brief Mount a LittleFS partition without publishing it in the VFS.
 *
 * esp_vfs_littlefs_register() does two separable things: it mounts the
 * filesystem, and it registers the driver at a base path so that paths route to
 * it. This does only the first, and hands back the driver so a caller can
 * invoke it directly.
 *
 * That is what a stackable filesystem needs. A VFS layered on top of this one
 * -- adding permission checks, a union mount, an overlay -- has to be the only
 * name in the namespace, or the layer beneath it stays addressable and the
 * layering can be bypassed by spelling the lower path. Holding the ops and
 * context instead of routing through a second base path avoids that entirely.
 *
 * `conf->base_path` may be NULL or "". It is stored for the port's own
 * F_GETPATH handling and is not registered anywhere.
 *
 * @param conf      Mount configuration, as for esp_vfs_littlefs_register().
 * @param out_ops   Receives the driver's operations table.
 * @param out_ctx   Receives the context to pass as those operations' first
 *                  argument.
 *
 * @return ESP_OK, or the error esp_vfs_littlefs_register() would have given.
 *         When the mount itself failed, errno says why: EBADMSG for a corrupt
 *         filesystem, EIO for a flash error, EINVAL for a bad superblock or a
 *         partition smaller than the filesystem.
 */
esp_err_t esp_littlefs_mount(const esp_vfs_littlefs_conf_t *conf,
                             const esp_vfs_fs_ops_t **out_ops, void **out_ctx);

'''

SOURCE_ADDITION = '''
esp_err_t esp_littlefs_setattr(const char *partition_label, const char *path,
                               uint8_t type, const void *buf, size_t size)
{
    int index;
    esp_err_t err = esp_littlefs_by_label(partition_label, &index);
    if (err != ESP_OK) return err;

    esp_littlefs_t *efs = _efs[index];
    sem_take(efs);
    int res = lfs_setattr(efs->fs, path, type, buf, size);
    sem_give(efs);

    if (res < 0) {
        errno = lfs_errno_remap(res);
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to set attr %u on \\"%s\\" (%d)",
                 (unsigned)type, path, res);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_littlefs_getattr(const char *partition_label, const char *path,
                               uint8_t type, void *buf, size_t size,
                               size_t *out_size)
{
    int index;
    esp_err_t err = esp_littlefs_by_label(partition_label, &index);
    if (err != ESP_OK) return err;

    esp_littlefs_t *efs = _efs[index];
    sem_take(efs);
    lfs_ssize_t res = lfs_getattr(efs->fs, path, type, buf, size);
    sem_give(efs);

    if (res < 0) {
        if (res != LFS_ERR_NOATTR) {
            errno = lfs_errno_remap(res);
        }
        return (res == LFS_ERR_NOATTR) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (out_size) *out_size = (size_t)res;
    return ESP_OK;
}

esp_err_t esp_littlefs_removeattr(const char *partition_label, const char *path,
                                  uint8_t type)
{
    int index;
    esp_err_t err = esp_littlefs_by_label(partition_label, &index);
    if (err != ESP_OK) return err;

    esp_littlefs_t *efs = _efs[index];
    sem_take(efs);
    int res = lfs_removeattr(efs->fs, path, type);
    sem_give(efs);

    if (res < 0 && res != LFS_ERR_NOATTR) {
        errno = lfs_errno_remap(res);
        return ESP_FAIL;
    }
    return ESP_OK;
}

'''

# A failed mount says why in errno, so the caller can name the reason.
MOUNT_ERR_ANCHOR = '''        if (res != LFS_ERR_OK) {
            ESP_LOGE(ESP_LITTLEFS_TAG, "mount failed, %s (%i)", esp_littlefs_errno(res), res);
            err = ESP_FAIL;
            goto exit;
        }'''

MOUNT_ERR_REPLACEMENT = '''        if (res != LFS_ERR_OK) {
            ESP_LOGE(ESP_LITTLEFS_TAG, "mount failed, %s (%i)", esp_littlefs_errno(res), res);
            errno = lfs_errno_remap(res);   /* espix: the mount's reason */
            err = ESP_FAIL;
            goto exit;
        }'''

MARK_MOUNT_ERR = "espix: the mount's reason"

# lfs_fs_grow() asserts when the partition is smaller than the filesystem, which
# is what a shrunken partition table produces. Refuse the mount instead.
GROW_ANCHOR = '''            {
                res = lfs_fs_grow(efs->fs, efs->partition->size / efs->cfg.block_size);
            }
            if (res != LFS_ERR_OK) {
                ESP_LOGE(ESP_LITTLEFS_TAG, "FS grow failed, %s (%i)", esp_littlefs_errno(res), res);
                err = ESP_FAIL;
                goto exit;
            }'''

GROW_REPLACEMENT = '''            {
                const lfs_size_t part_blocks = efs->partition->size / efs->cfg.block_size;
                if (part_blocks < efs->fs->block_count) {    /* espix: never shrink */
                    ESP_LOGE(ESP_LITTLEFS_TAG, "filesystem has %u blocks, its partition %u",
                             (unsigned)efs->fs->block_count, (unsigned)part_blocks);
                    res = LFS_ERR_INVAL;
                } else {
                    res = lfs_fs_grow(efs->fs, part_blocks);
                }
            }
            if (res != LFS_ERR_OK) {
                ESP_LOGE(ESP_LITTLEFS_TAG, "FS grow failed, %s (%i)", esp_littlefs_errno(res), res);
                errno = lfs_errno_remap(res);
                err = ESP_FAIL;
                goto exit;
            }'''

MARK_GROW = "espix: never shrink"

# Errors as Linux reports them. Each is (what, file, anchor, replacement), and
# the replacement's "espix:" comment is its marker.
ERROR_EDITS = [
    ("fstat from the file", "src", '''    res = lfs_stat(efs->fs, file->path, &info);''',
     '''    info.type = LFS_TYPE_REG;   /* espix: from the open file, not its path */
    res = lfs_file_size(efs->fs, &file->file);
    info.size = (lfs_size_t)res;'''),

    # A full disk is the caller's ENOSPC; Linux logs nothing for a refused write.
    ("nospc quiet", "lfs", '''            LFS_ERROR("No more free space 0x%"PRIx32,''',
     '''            /* espix: ENOSPC is the caller's answer, not a log line per write */
            LFS_DEBUG("No more free space 0x%"PRIx32,'''),

    # The error a write could not recover from, for close() to report.
    ("write error field", "api", '''    uint32_t hash;
    struct _vfs_littlefs_file_t * next;''',
     '''    int espix_werr;   /* espix: the write error close() reports */
    uint32_t hash;
    struct _vfs_littlefs_file_t * next;'''),

    # littlefs names a full disk ENAMETOOLONG when it creates a file.
    ("open nospc", "src", '''    if( res < 0 ) {
        errno = lfs_errno_remap(res);
        esp_littlefs_free_fd(efs, fd);
        sem_give(efs);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to open file %s. Error %s (%d)",''',
     '''    if (res == LFS_ERR_NAMETOOLONG) {   /* espix: a full disk, unless the name is long */
        const char *base = strrchr(path, '/');
        if (strlen(base != NULL ? base + 1 : path) <= efs->fs->name_max) {
            res = LFS_ERR_NOSPC;
        }
    }
    if( res < 0 ) {
        errno = lfs_errno_remap(res);
        esp_littlefs_free_fd(efs, fd);
        sem_give(efs);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to open file %s. Error %s (%d)",'''),

    # An open whose commit fails returns the error, not an fd to a file that
    # will silently not exist.
    ("open sync", "src", '''    if(res < 0){
        errno = lfs_errno_remap(res);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to sync at opening file \\"%s\\". Error %s (%d)",
                file->path, esp_littlefs_errno(res), res);
#else
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to sync at opening file %d. Error %d", fd, res);
#endif
    }''',
     '''    if(res < 0){   /* espix: the open fails with the commit's error */
        lfs_file_close(efs->fs, &file->file);
        esp_littlefs_free_fd(efs, fd);
        sem_give(efs);
        errno = lfs_errno_remap(res);
        return LFS_ERR_INVAL;
    }'''),

    # A write that runs out of space keeps what was accepted, as a short write,
    # as Linux does. NOSPC comes from the block allocator before the file is
    # touched, so syncing it then is safe; otherwise littlefs drops every byte
    # since the last sync and close() returns 0.
    ("write nospc", "src", '''    res = lfs_file_write(efs->fs, &file->file, data, size);
#ifdef CONFIG_LITTLEFS_FLUSH_FILE_EVERY_WRITE''',
     '''    const lfs_soff_t start = (file->file.flags & LFS_O_APPEND)
        ? lfs_file_size(efs->fs, &file->file) : (lfs_soff_t)file->file.pos;
    res = lfs_file_write(efs->fs, &file->file, data, size);
    res = espix_write_failed(efs, file, res, start);   /* espix: keep what was accepted */
#ifdef CONFIG_LITTLEFS_FLUSH_FILE_EVERY_WRITE'''),

    ("pwrite nospc", "src", '''    /* Write out the data.  */
    res = lfs_file_write(efs->fs, &file->file, src, size);''',
     '''    /* Write out the data.  */
    res = lfs_file_write(efs->fs, &file->file, src, size);
    res = espix_write_failed(efs, file, res, (lfs_soff_t)offset);   /* espix: keep what pwrite accepted */'''),

    ("write helper", "src", '''static ssize_t vfs_littlefs_write(void* ctx, int fd, const void * data, size_t size) {''',
     '''/* espix: on NOSPC, commit what this write placed and report it as a short
 * write. Any other failure is remembered for close(). */
static ssize_t espix_write_failed(esp_littlefs_t *efs, vfs_littlefs_file_t *file,
                                  ssize_t res, lfs_soff_t start)
{
    if (res >= 0) {
        file->espix_werr = 0;
        return res;
    }
    if (res == LFS_ERR_NOSPC && lfs_file_sync(efs->fs, &file->file) == 0) {
        const lfs_soff_t done = (lfs_soff_t)file->file.pos - start;
        file->espix_werr = 0;
        return done > 0 ? (ssize_t)done : res;
    }
    file->espix_werr = (int)res;
    return res;
}

static ssize_t vfs_littlefs_write(void* ctx, int fd, const void * data, size_t size) {'''),

    # littlefs closes an errored file without syncing it and returns 0, which
    # loses the data written since the last sync without a word.
    ("close lost", "src", '''    res = lfs_file_close(efs->fs, &file->file);
    if(res < 0){
        errno = lfs_errno_remap(res);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to close file \\"%s\\". Error %s (%d)",''',
     '''    const bool lost = (file->file.flags & LFS_F_ERRED) != 0;   /* espix: report lost data */
    res = lfs_file_close(efs->fs, &file->file);
    if (res == 0 && lost) {
        res = file->espix_werr < 0 ? file->espix_werr : LFS_ERR_IO;
    }
    if(res < 0){
        errno = lfs_errno_remap(res);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to close file \\"%s\\". Error %s (%d)",'''),

    # A usage figure littlefs could not compute is an error, not a full disk.
    ("used bytes", "src", '''    if(used_bytes) {
        uint64_t used_bytes_local = (uint64_t)efs->cfg.block_size * lfs_fs_size(efs->fs);''',
     '''    const lfs_ssize_t used_blocks = used_bytes ? lfs_fs_size(efs->fs) : 0;
    if (used_blocks < 0) {   /* espix: a failed count is not a full disk */
        errno = lfs_errno_remap(used_blocks);
        *used_bytes = SIZE_MAX;
    } else if(used_bytes) {
        uint64_t used_bytes_local = (uint64_t)efs->cfg.block_size * used_blocks;'''),

    # A failed program or erase is told to whoever asked, so the filesystem
    # can stop writing to flash that refuses it, as ext4's errors=remount-ro.
    ("flash hook", "part", '''#ifdef CONFIG_LITTLEFS_MMAP_PARTITION
int littlefs_esp_part_read_mmap(''',
     '''static esp_littlefs_flash_hook_t s_flash_hook;   /* espix: told of a failed program or erase */

void esp_littlefs_set_flash_hook(esp_littlefs_flash_hook_t hook)
{
    s_flash_hook = hook;
}

static void flash_failed(esp_littlefs_t *efs, bool erase, size_t off, esp_err_t err)
{
    if (s_flash_hook != NULL) {
        s_flash_hook(efs->partition, erase, off, err);
    }
}

#ifdef CONFIG_LITTLEFS_MMAP_PARTITION
int littlefs_esp_part_read_mmap('''),

    ("flash hook write", "part", '''        ESP_LOGE(ESP_LITTLEFS_TAG, "failed to write addr %08x, size %08x, err %d", (unsigned int) part_off, (unsigned int) size, err);
        return LFS_ERR_IO;''',
     '''        ESP_LOGE(ESP_LITTLEFS_TAG, "failed to write addr %08x, size %08x, err %d", (unsigned int) part_off, (unsigned int) size, err);
        flash_failed(efs, false, part_off, err);   /* espix: hook on a failed program */
        return LFS_ERR_IO;'''),

    ("flash hook erase", "part", '''        ESP_LOGE(ESP_LITTLEFS_TAG, "failed to erase addr %08x, size %08x, err %d", (unsigned int) part_off, (unsigned int) c->block_size, err);
        return LFS_ERR_IO;''',
     '''        ESP_LOGE(ESP_LITTLEFS_TAG, "failed to erase addr %08x, size %08x, err %d", (unsigned int) part_off, (unsigned int) c->block_size, err);
        flash_failed(efs, true, part_off, err);   /* espix: hook on a failed erase */
        return LFS_ERR_IO;'''),

    ("flash hook api", "header", '''#ifdef __cplusplus
} // extern "C"
#endif''',
     '''/**
 * @brief Called after a program or erase of a littlefs partition fails.
 * espix: one hook for every mounted partition; NULL removes it.
 */
typedef void (*esp_littlefs_flash_hook_t)(const esp_partition_t *partition,
                                          bool erase, size_t offset, esp_err_t err);
void esp_littlefs_set_flash_hook(esp_littlefs_flash_hook_t hook);

/**
 * @brief Unmount a mounted partition and mount it again, from what is on flash.
 *
 * ESP_ERR_INVALID_STATE while a file or directory is open on it. If the mount
 * fails, the partition is left unmounted and errno says why: the caller must
 * stop using its ops.
 */
esp_err_t esp_littlefs_remount(const char *partition_label);

#ifdef __cplusplus
} // extern "C"
#endif'''),

    ("remount", "src", MOUNT_ANCHOR,
     '''/* espix: unmount and mount again, so nothing of a failed write stays in RAM */
esp_err_t esp_littlefs_remount(const char *partition_label)
{
    int index;
    esp_err_t err = esp_littlefs_by_label(partition_label, &index);
    if (err != ESP_OK) {
        return err;
    }
    esp_littlefs_t *efs = _efs[index];

    sem_take(efs);
    if (efs->fs->mlist != NULL) {
        sem_give(efs);
        return ESP_ERR_INVALID_STATE;
    }
    lfs_unmount(efs->fs);
    const int res = lfs_mount(efs->fs, &efs->cfg);
    sem_give(efs);
    if (res < 0) {
        errno = lfs_errno_remap(res);
        return ESP_FAIL;
    }
    return ESP_OK;
}

''' + MOUNT_ANCHOR),

    # A symbolic link or a socket's name is a file whose mode attribute says so: the listing reads
    # it from the block it has at hand.
    ("dir attr", "lfs", '''int lfs_dir_read(lfs_t *lfs, lfs_dir_t *dir, struct lfs_info *info) {''',
     '''/* espix: an attribute of the entry lfs_dir_read() returned last */
lfs_ssize_t lfs_dir_readattr(lfs_t *lfs, lfs_dir_t *dir, uint8_t type, void *buffer, lfs_size_t size) {
    if (dir->id == 0) {
        return LFS_ERR_NOATTR;
    }
    const lfs_stag_t tag = lfs_dir_get(lfs, &dir->m, LFS_MKTAG(0x7ff, 0x3ff, 0),
            LFS_MKTAG(LFS_TYPE_USERATTR + type, dir->id - 1, size), buffer);
    return (tag < 0) ? tag : lfs_tag_size(tag);
}

int lfs_dir_read(lfs_t *lfs, lfs_dir_t *dir, struct lfs_info *info) {'''),

    ("dir attr use", "src", '''static int vfs_littlefs_readdir_r(void* ctx, DIR* pdir,
        struct dirent* entry, struct dirent** out_dirent) {''',
     '''lfs_ssize_t lfs_dir_readattr(lfs_t *lfs, lfs_dir_t *dir, uint8_t type, void *buffer, lfs_size_t size);   /* espix: patched in */

static int vfs_littlefs_readdir_r(void* ctx, DIR* pdir,
        struct dirent* entry, struct dirent** out_dirent) {'''),

    ("dirent link", "src", '''    }while( res>0 && (strcmp(info.name, ".") == 0 || strcmp(info.name, "..") == 0));
    sem_give(efs);
    if (res < 0) {
        errno = lfs_errno_remap(res);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to readdir \\"%s\\". Error %s (%d)",''',
     '''    }while( res>0 && (strcmp(info.name, ".") == 0 || strcmp(info.name, "..") == 0));
    uint8_t posix[6] = { 0 };   /* espix: ESPIX_FS_ATTR_POSIX, its mode first */
    const uint8_t special = (res > 0 && info.type == LFS_TYPE_REG &&
                             lfs_dir_readattr(efs->fs, &dir->d, 0x70, posix, sizeof(posix)) >= 2) ? posix[1] >> 4 : 0;
    sem_give(efs);
    if (res < 0) {
        errno = lfs_errno_remap(res);
#ifndef CONFIG_LITTLEFS_USE_ONLY_HASH
        ESP_LOGV(ESP_LITTLEFS_TAG, "Failed to readdir \\"%s\\". Error %s (%d)",'''),

    ("dirent type", "src", '''        entry->d_type = info.type == LFS_TYPE_REG ? DT_REG : DT_DIR;''',
     '''        entry->d_type = special ? special : info.type == LFS_TYPE_REG ? DT_REG : DT_DIR;   /* espix: DT_LNK, DT_SOCK */'''),

    ("dirent fifo", "src", '''        entry->d_type = special ? special : info.type == LFS_TYPE_REG ? DT_REG : DT_DIR;   /* espix: DT_LNK, DT_SOCK */''',
     '''        entry->d_type = special == 1 ? DT_FIFO     /* espix: DT_FIFO is not its S_IFIFO's bits */
                      : special ? special : info.type == LFS_TYPE_REG ? DT_REG : DT_DIR;   /* espix: DT_LNK, DT_SOCK */'''),

    ("info error", "src", '''    err = esp_littlefs_by_label(partition_label, &index);
    if(err != ESP_OK) return err;
    get_total_and_used_bytes(_efs[index], total_bytes, used_bytes);

    return ESP_OK;''',
     '''    err = esp_littlefs_by_label(partition_label, &index);
    if(err != ESP_OK) return err;
    get_total_and_used_bytes(_efs[index], total_bytes, used_bytes);

    /* espix: SIZE_MAX is a failed count; errno says why */
    return (used_bytes != NULL && *used_bytes == SIZE_MAX) ? ESP_FAIL : ESP_OK;'''),
]


def die(msg):
    print(f"patch-littlefs: {msg}", file=sys.stderr)
    sys.exit(1)


def check_version(lock):
    """Refuse to patch a version this was not written against.

    A dependency bump should be a deliberate act: the anchors below are the
    port's own source, and there is no promise they survive a release.
    """
    if not lock.exists():
        return  # first configure, before the manager has written one
    text = lock.read_text(encoding="utf-8")

    # Anchored to the component's own indentation. A looser `\s+version:` finds
    # the nested `- name: idf / version: '>=5.0'` requirement first and reports
    # the wrong version -- which it did, on the first run of this script.
    m = re.search(r"^  joltwallet/littlefs:\n(?:.*?\n)*?^    version: (\S+)$",
                  text, re.M)
    if m and m.group(1).strip("'\"") != EXPECTED_VERSION:
        die(
            f"joltwallet/littlefs is {m.group(1)}, but this patch was written "
            f"for {EXPECTED_VERSION}.\n"
            f"  Re-check the anchors in tools/patch-littlefs.py against the new "
            f"source, then update EXPECTED_VERSION.\n"
            f"  If the version now provides esp_littlefs_setattr itself, delete "
            f"this script and the hook in CMakeLists.txt."
        )


def insert_after(path, anchor, addition, what, marker, replacement=None):
    """Put `addition` in front of `anchor`, or swap the anchor for `replacement`.

    Named for what it does in the common case. The replacement form exists for
    the one addition that has to go *at* a line rather than before a block --
    adding an #include next to an existing one.
    """
    text = path.read_text(encoding="utf-8")

    if marker in text:
        return False  # this insertion is already in; configure runs every build

    n = text.count(anchor)
    if n != 1:
        die(
            f"{what}: expected exactly one anchor, found {n}.\n"
            f"  file:   {path}\n"
            f"  anchor: {anchor.splitlines()[0]!r}\n"
            f"  The upstream source moved. Re-derive the anchor rather than "
            f"loosening this check."
        )

    new = replacement if replacement is not None else addition + anchor
    path.write_text(text.replace(anchor, new, 1), encoding="utf-8")
    return True


def main():
    root = Path(__file__).resolve().parent.parent
    comp = root / "managed_components" / COMPONENT

    if not comp.is_dir():
        # Nothing downloaded yet. Not an error: CMake reconfigures after the
        # component manager runs, and this will be called again.
        return 0

    # The build passes its target's lock; by hand, every target's.
    for lock in ([Path(sys.argv[1])] if len(sys.argv) > 1 else sorted(root.glob("dependencies.lock.*"))):
        check_version(lock)

    header = comp / "include" / "esp_littlefs.h"
    source = comp / "src" / "esp_littlefs.c"
    for p in (header, source):
        if not p.is_file():
            die(f"expected {p} to exist")

    done = [
        insert_after(header, INCLUDE_ANCHOR, "", "header include",
                     MARK_INCLUDE, replacement=INCLUDE_ADDITION),
        insert_after(header, HEADER_ANCHOR, HEADER_ADDITION, "header",
                     MARK_ATTRS),
        insert_after(source, SOURCE_ANCHOR, SOURCE_ADDITION, "source attrs",
                     MARK_ATTRS),
        insert_after(source, MOUNT_ANCHOR, MOUNT_ADDITION, "source mount",
                     MARK_MOUNT),
        insert_after(source, MOUNT_ERR_ANCHOR, "", "mount errno",
                     MARK_MOUNT_ERR, replacement=MOUNT_ERR_REPLACEMENT),
        insert_after(source, GROW_ANCHOR, "", "grow guard",
                     MARK_GROW, replacement=GROW_REPLACEMENT),
    ]

    files = {"src": source, "header": header,
             "api": comp / "src" / "littlefs_api.h",
             "part": comp / "src" / "littlefs_esp_part.c",
             "lfs": comp / "src" / "littlefs" / "lfs.c"}
    for what, key, anchor, replacement in ERROR_EDITS:
        marker = re.search(r"espix:[^*\n]*", replacement).group(0).rstrip()
        done.append(insert_after(files[key], anchor, "", what, marker,
                                 replacement=replacement))

    if any(done):
        print(f"patch-littlefs: patched {COMPONENT} {EXPECTED_VERSION}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
