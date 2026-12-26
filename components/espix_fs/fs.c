/*
 * espix root filesystem: mount, layout, path resolution.
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_littlefs.h"
#include "esp_partition.h"
#include "esp_vfs.h"

#include "espix_fs.h"
#include "espix_kernel.h"

#include "espix_fs_priv.h"
#include "espix_vfs_priv.h"

#define TAG "fs"

/*
 * off_t is 64 bits here, and that is not a default -- cmake/offt64.h makes it so,
 * with a force-include, because the toolchain's is a 32-bit long and nothing in
 * IDF offers to widen it (docs/UPSTREAM.md). A file larger than 4 GiB could not be
 * reported or seeked while that was true, whatever the driver could do.
 *
 * Asserted rather than assumed, and here rather than in a test: a toolchain bump
 * that renames a guard, or a build that loses the include, would revert every
 * struct stat in the image in silence, and the symptom -- a 5 GiB file listing as
 * its low 32 bits -- looks like a filesystem bug. This turns it into a compile
 * error naming the file that explains it.
 */
_Static_assert(sizeof(off_t) == 8, "off_t is not 64 bits: see cmake/offt64.h");
_Static_assert(sizeof(((struct stat *)0)->st_size) == 8,
               "struct stat's size regressed to 32 bits");

/*
 * lseek64: cmake/offt64.h names every lseek() compiled with it this, so the
 * definition below emits that symbol. The plain `lseek` is esp_libc's 32-bit
 * one, kept for the prebuilt picolibc's fdopen/fseek, and reaches this same VFS
 * call through the 32-bit _lseek_r (tools/patch-libc-offt.py).
 */
off_t lseek(int fd, off_t offset, int whence)
{
    return esp_vfs_lseek(__getreent(), fd, offset, whence);
}

/* Created on first boot so a freshly-formatted filesystem still looks sane,
 * even without the baked fsroot image. /mnt is the conventional place to mount
 * a removable filesystem, and having it there is what lets `mount sda1 /mnt`
 * work on a device whose image predates mounting. */
static const char *const k_skeleton[] = {
    "/bin", "/etc", "/home", "/mnt", "/run", "/tmp", "/var", "/var/log",
};

static bool s_mounted;

bool espix_fs_is_mounted(void)
{
    return s_mounted;
}

/*
 * /tmp has to survive as a place, not as contents. A failed OTA leaves its
 * image there -- 3.6 MB on a 12 MB filesystem -- and nothing in it is meant to
 * outlive a boot, so it is emptied here, right after the mount and before
 * anything can use it.
 */
static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        unlink(path);
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[320];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        struct stat st;
        if (espix_fs_lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tree(child);
        } else {
            unlink(child);
        }
    }
    closedir(d);
    rmdir(path);
}

/* In batches of 32 names, until a batch removes nothing. */
static void clear_tmp(void)
{
    char names[32][64];

    for (;;) {
        size_t n = 0;
        DIR *d = opendir("/tmp");
        if (d == NULL) {
            return;
        }
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < 32) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            strlcpy(names[n], de->d_name, sizeof(names[n]));
            n++;
        }
        closedir(d);

        size_t removed = 0;
        for (size_t i = 0; i < n; i++) {
            char child[320];
            snprintf(child, sizeof(child), "/tmp/%s", names[i]);
            struct stat st;
            if (espix_fs_lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
                remove_tree(child);
            } else {
                unlink(child);
            }
            removed += (espix_fs_lstat(child, &st) != 0);
        }
        if (n < 32 || removed == 0) {
            return;
        }
    }
}

static void ensure_skeleton(void)
{
    for (size_t i = 0; i < sizeof(k_skeleton) / sizeof(k_skeleton[0]); i++) {
        if (mkdir(k_skeleton[i], 0755) == 0) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "created %s", k_skeleton[i]);
        } else if (errno != EEXIST) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "mkdir %s failed: %s",
                       k_skeleton[i], strerror(errno));
        }
    }
}

/*
 * The root when the rootfs will not mount: an empty "/" that refuses changes,
 * so the serial console, /dev and /proc still work and nothing is formatted.
 */
static int absent_open(void *ctx, const char *path, int flags, int mode)
{
    (void)ctx; (void)path; (void)flags; (void)mode;
    errno = ENOENT;
    return -1;
}

static int absent_stat(void *ctx, const char *path, struct stat *st)
{
    (void)ctx;
    if (strcmp(path, "/") != 0) {
        errno = ENOENT;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFDIR | 0755;
    return 0;
}

static DIR *absent_opendir(void *ctx, const char *name)
{
    (void)ctx;
    if (strcmp(name, "/") != 0) {
        errno = ENOENT;
        return NULL;
    }
    DIR *d = calloc(1, sizeof(DIR));
    if (d == NULL) {
        errno = ENOMEM;
    }
    return d;
}

static struct dirent *absent_readdir(void *ctx, DIR *d)
{
    (void)ctx; (void)d;
    return NULL;
}

static int absent_readdir_r(void *ctx, DIR *d, struct dirent *e,
                            struct dirent **out)
{
    (void)ctx; (void)d; (void)e;
    *out = NULL;
    return 0;
}

static int absent_closedir(void *ctx, DIR *d)
{
    (void)ctx;
    free(d);
    return 0;
}

static const esp_vfs_dir_ops_t s_absent_dir = {
    .stat_p      = absent_stat,
    .opendir_p   = absent_opendir,
    .readdir_p   = absent_readdir,
    .readdir_r_p = absent_readdir_r,
    .closedir_p  = absent_closedir,
};

static const esp_vfs_fs_ops_t s_absent_ops = {
    .open_p = absent_open,
    .dir    = &s_absent_dir,
};

static int s_absent_ctx;            /* identity only */

static const esp_partition_t *root_partition(const char *label)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_ANY, label);
}

/* Never formatted: all 0xFF where littlefs keeps its two superblocks. */
static bool partition_blank(const esp_partition_t *part)
{
    uint32_t buf[64];

    for (size_t off = 0; off < 2 * 4096 && off < part->size; off += sizeof(buf)) {
        if (esp_partition_read(part, off, buf, sizeof(buf)) != ESP_OK) {
            return false;
        }
        for (size_t i = 0; i < sizeof(buf) / sizeof(buf[0]); i++) {
            if (buf[i] != 0xFFFFFFFFu) {
                return false;
            }
        }
    }
    return true;
}

bool espix_fs_partition_blank(const char *label)
{
    const esp_partition_t *part = root_partition(label);
    return part != NULL && partition_blank(part);
}

static const char *mount_reason(int why)
{
    switch (why) {
    case EBADMSG: return "it is corrupt";
    case EIO:     return "the flash could not be read";
    case EINVAL:  return "its superblock or size does not fit the partition";
    case ENOMEM:  return "out of memory";
    case 0:       return "no reason given";
    default:      return strerror(why);
    }
}

espix_fs_root_t espix_fs_root_state(void)
{
    if (!s_mounted) {
        return ESPIX_FS_ROOT_ABSENT;
    }
    return espix_vfs_read_only("/") ? ESPIX_FS_ROOT_RO : ESPIX_FS_ROOT_RW;
}

esp_err_t espix_fs_mkfs(const char *label)
{
    if (label == NULL || strcmp(label, ESPIX_FS_ROOT_PARTITION) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_littlefs_format(label);
    espix_klog(err == ESP_OK ? ESPIX_KLOG_INFO : ESPIX_KLOG_ERROR, TAG,
               "mkfs %s: %s", label, err == ESP_OK ? "done" : esp_err_to_name(err));
    return err;
}

/* What the root is when there is no rootfs. Never fails boot over it. */
static esp_err_t mount_absent(void)
{
    const esp_err_t err = espix_vfs_register_root(&s_absent_ops, &s_absent_ctx);
    if (err != ESP_OK) {
        return err;
    }
    espix_vfs_root_set_absent(&s_absent_ops, &s_absent_ctx);
    (void)espix_fs_wake_init();
    (void)espix_mem_mount();
    return ESP_OK;
}

/*
 * A program or erase of the rootfs failed: stop writing to it, as ext4's
 * errors=remount-ro does. Runs inside littlefs, under its lock.
 */
static void flash_failed(const esp_partition_t *part, bool erase, size_t off,
                         esp_err_t err)
{
    if (strcmp(part->label, ESPIX_FS_ROOT_PARTITION) != 0 ||
        espix_vfs_read_only("/")) {
        return;
    }
    espix_vfs_root_set_read_only(true);
    espix_klog(ESPIX_KLOG_ERROR, TAG,
               "flash %s failed at 0x%x (%s); / is read-only now. "
               "`mount -o remount,rw /` tries again",
               erase ? "erase" : "write", (unsigned)(part->address + off),
               esp_err_to_name(err));
}

esp_err_t espix_fs_remount_root(bool read_only)
{
    if (!s_mounted) {
        return ESP_ERR_NOT_FOUND;
    }
    if (read_only == espix_vfs_read_only("/")) {
        return ESP_OK;
    }
    if (read_only) {
        espix_vfs_root_set_read_only(true);
        espix_klog(ESPIX_KLOG_INFO, TAG, "/ remounted read-only");
        return ESP_OK;
    }

    /* Mounted again from flash, so nothing a failed write left in RAM stays. */
    errno = 0;
    const esp_err_t err = esp_littlefs_remount(ESPIX_FS_ROOT_PARTITION);
    if (err == ESP_ERR_INVALID_STATE) {
        return err;
    }
    if (err != ESP_OK) {
        const int why = errno;
        s_mounted = false;
        espix_vfs_root_set_absent(&s_absent_ops, &s_absent_ctx);
        espix_klog(ESPIX_KLOG_ERROR, TAG, "rootfs will not mount again: %s; "
                   "running without it", mount_reason(why));
        errno = why;
        return ESP_FAIL;
    }
    espix_vfs_root_set_read_only(false);
    espix_klog(ESPIX_KLOG_INFO, TAG, "/ remounted read-write");
    return ESP_OK;
}

static void unmount_all(int64_t deadline_us);

esp_err_t espix_fs_mount_root(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    (void)espix_shutdown_add(ESPIX_SHUTDOWN_STORAGE, unmount_all, "storage");

    /*
     * Two steps, and keeping them apart is the point.
     *
     * esp_littlefs_mount() mounts the filesystem and hands back the driver
     * without registering it at any base path, so littlefs is live and
     * addressable by no path at all. espix then registers its own VFS at ""
     * -- the fallback, which is what makes a filesystem the root -- and calls
     * littlefs through the returned ops.
     *
     * That ordering is what gives espix somewhere to stand: every file call in
     * the system now passes through espix_fs_access_check() before reaching
     * the filesystem, including an app's fopen(), which used to bypass espix
     * entirely. See vfs.c, and docs/ARCHITECTURE.md for why the check belongs
     * at this layer rather than inside a filesystem.
     *
     * Registering littlefs at a path as well would undo it: that path would
     * reach the filesystem with the checks skipped.
     *
     * base_path is "" rather than NULL so the port's F_GETPATH answers with
     * the same absolute paths espix uses.
     *
     * Only a blank partition is formatted, which is first boot. A filesystem
     * that will not mount is left as it is, as Linux leaves a root it cannot
     * mount: the files may still be recoverable, and `mkfs` is the user's call.
     */
    esp_vfs_littlefs_conf_t conf = {
        .base_path              = "",
        .partition_label        = ESPIX_FS_ROOT_PARTITION,
        .format_if_mount_failed = false,
        .grow_on_mount          = true,
    };

    const esp_vfs_fs_ops_t *lower_ops = NULL;
    void                   *lower_ctx = NULL;

    esp_littlefs_set_flash_hook(flash_failed);

    errno = 0;
    esp_err_t err = esp_littlefs_mount(&conf, &lower_ops, &lower_ctx);
    if (err != ESP_OK) {
        const int why = errno;
        const esp_partition_t *part = root_partition(ESPIX_FS_ROOT_PARTITION);

        if (part != NULL && partition_blank(part)) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s is blank; creating a filesystem",
                       ESPIX_FS_ROOT_PARTITION);
            conf.format_if_mount_failed = true;
            err = esp_littlefs_mount(&conf, &lower_ops, &lower_ctx);
        } else if (part == NULL) {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "no partition named %s",
                       ESPIX_FS_ROOT_PARTITION);
        } else {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "rootfs will not mount: %s",
                       mount_reason(why));
        }
    }

    /* Before the root is registered, so the first open cannot race the table's
     * mutex being created. */
    espix_synth_init();

    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG,
                   "running without a rootfs; nothing was formatted. "
                   "`mkfs %s` makes a new, empty one", ESPIX_FS_ROOT_PARTITION);
        return mount_absent();
    }

    err = espix_vfs_register_root(lower_ops, lower_ctx);
    if (err != ESP_OK) {
        return err;
    }

    /* IDF's eventfd VFS, for the per-process wake descriptor. Its fds are
     * found by index rather than by path, so it sits beside the root rather
     * than inside it. */
    (void)espix_fs_wake_init();

    s_mounted = true;
    /* The synthetic trees first, so /dev and /proc exist because their trees
     * were registered rather than because a skeleton lists them. */
    espix_synth_ensure_mounts();
    ensure_skeleton();
    clear_tmp();
    (void)espix_mem_mount();

    /* No chdir() here on purpose. ESP-IDF has no process-wide working
     * directory: chdir() is a hardcoded ENOSYS stub and getcwd() always answers
     * "/" (esp_libc/src/realpath.c). espix's cwd lives only in
     * espix_session_t.cwd, and every command resolves through
     * espix_fs_resolve() to an absolute path before touching the filesystem —
     * which is why nothing here ever depended on the syscall. */

    espix_fs_info_t info;
    if (espix_fs_stat_root(&info) == ESP_OK) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "rootfs mounted, %u KB used of %u KB",
                   (unsigned)(info.used_bytes / 1024),
                   (unsigned)(info.total_bytes / 1024));
    } else {
        espix_klog(ESPIX_KLOG_INFO, TAG, "rootfs mounted");
    }

    return ESP_OK;
}

esp_err_t espix_fs_stat_root(espix_fs_info_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    return esp_littlefs_info(ESPIX_FS_ROOT_PARTITION,
                             &out->total_bytes, &out->used_bytes);
}

/*
 * Normalise an absolute path in place: collapse "//", drop ".", resolve ".."
 * by popping the previous segment, and strip any trailing slash. `buf` must
 * already start with '/'.
 */
static void normalise(char *buf)
{
    char *out = buf;         /* write cursor; buf[0] == '/' stays put */
    const char *in = buf + 1;

    out++;   /* keep the leading slash */

    while (*in != '\0') {
        /* Start of a segment; skip redundant separators. */
        if (*in == '/') {
            in++;
            continue;
        }

        const char *seg = in;
        while (*in != '\0' && *in != '/') {
            in++;
        }
        const size_t seg_len = (size_t)(in - seg);

        if (seg_len == 1 && seg[0] == '.') {
            continue;
        }
        if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') {
            /* Pop the last written segment, if any. */
            while (out > buf + 1 && out[-1] != '/') {
                out--;
            }
            if (out > buf + 1) {
                out--;      /* drop the separator too */
            }
            continue;
        }

        if (out > buf + 1) {
            *out++ = '/';
        }
        memmove(out, seg, seg_len);
        out += seg_len;
    }

    *out = '\0';
}

esp_err_t espix_fs_resolve(const char *cwd, const char *path,
                           char *out, size_t out_len)
{
    if (out == NULL || out_len < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cwd == NULL || cwd[0] == '\0') {
        cwd = "/";
    }

    int n;
    if (path == NULL || path[0] == '\0') {
        n = snprintf(out, out_len, "%s", cwd);
    } else if (path[0] == '/') {
        n = snprintf(out, out_len, "%s", path);
    } else if (strcmp(cwd, "/") == 0) {
        n = snprintf(out, out_len, "/%s", path);
    } else {
        n = snprintf(out, out_len, "%s/%s", cwd, path);
    }

    if (n < 0 || (size_t)n >= out_len) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* A link counts here where a `..` leaves it, or a slash says it is a directory. */
    const size_t len = (path != NULL) ? strlen(path) : 0;
    if (len > 0 && strstr(path, "/..") != NULL && espix_links_walk(cwd, path, out, out_len)) {
        return ESP_OK;
    }
    normalise(out);
    if (len > 1 && path[len - 1] == '/') {
        mode_t type;
        (void)espix_links_follow(out, out_len, &type);
    }
    return ESP_OK;
}

bool espix_fs_within(const char *abs_path, const char *dir)
{
    if (abs_path == NULL || dir == NULL || dir[0] == '\0') {
        return false;
    }
    if (strcmp(dir, "/") == 0) {
        return true;            /* contains everything */
    }

    const size_t len = strlen(dir);
    if (strncmp(abs_path, dir, len) != 0) {
        return false;
    }
    return abs_path[len] == '\0' || abs_path[len] == '/';
}

esp_err_t espix_fs_rm_rf(const char *abs_path)
{
    if (abs_path == NULL || abs_path[0] != '/') {
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st;
    if (espix_fs_lstat(abs_path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }

    if (!S_ISDIR(st.st_mode)) {
        return (unlink(abs_path) == 0) ? ESP_OK : ESP_FAIL;
    }

    DIR *dir = opendir(abs_path);
    if (dir == NULL) {
        return ESP_FAIL;
    }

    esp_err_t err = ESP_OK;
    int       why = 0;
    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

        char child[ESPIX_PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", abs_path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }

        /* Recursion depth is bounded by path length, which is bounded by
         * ESPIX_PATH_MAX, so this cannot run away. */
        err = espix_fs_rm_rf(child);
        if (err != ESP_OK) {
            /*
             * Held across the unwind, and restored below. errno is what carries
             * the *reason* -- a read-only volume answers EROFS, not ESP_FAIL --
             * and it would otherwise be lost to closedir() on the way out, which
             * is how a refusal came to be reported as a bare "ESP_FAIL".
             */
            why = errno;
            break;
        }
    }

    closedir(dir);

    if (err != ESP_OK) {
        errno = why;
        return err;
    }
    return (rmdir(abs_path) == 0) ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* Config files                                                        */
/* ------------------------------------------------------------------ */

FILE *espix_fs_replace_open(const char *path, char *tmp, size_t tmp_len)
{
    const int n = snprintf(tmp, tmp_len, "%s.tmp", path);
    if (n < 0 || (size_t)n >= tmp_len) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return fopen(tmp, "w");
}

esp_err_t espix_fs_replace_close(FILE *f, const char *tmp, const char *path)
{
    int why = 0;
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        why = errno;
    }
    if (fclose(f) != 0 && why == 0) {
        why = errno;
    }
    if (why == 0) {
        /* The replacement keeps the mode and owner of the file it replaces. */
        struct stat st;
        if (stat(path, &st) == 0) {
            (void)espix_fs_stamp(tmp, st.st_mode & ESPIX_MODE_BITS, (uint16_t)st.st_uid, (uint16_t)st.st_gid);
        }
        if (rename(tmp, path) != 0) {
            why = errno;
        }
    }
    if (why != 0) {
        unlink(tmp);
        errno = why;
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool espix_fs_conf_get(const char *path, const char *key,
                       char *out, size_t len)
{
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return false;
    }

    const size_t key_len = strlen(key);
    char  line[128];
    bool  found = false;

    while (fgets(line, sizeof(line), f) != NULL) {
        /*
         * A line longer than the buffer arrives in pieces, and the pieces
         * after the first carry no leading '#' -- so the tail of a long
         * comment can look like a setting. Drop the remainder and skip it.
         * Nothing legitimate here is this long.
         */
        if (strchr(line, '\n') == NULL && !feof(f)) {
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
            continue;
        }

        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '#' || *p == '\0') {
            continue;
        }
        if (strncmp(p, key, key_len) != 0 || p[key_len] != '=') {
            continue;
        }

        p += key_len + 1;
        p[strcspn(p, "\r\n")] = '\0';
        strlcpy(out, p, len);
        found = true;
        break;      /* first match wins */
    }

    fclose(f);
    return found;
}

/*
 * Flush and unmount every volume but the root at shutdown. The root is littlefs,
 * which is power-loss-safe; a FAT or ext volume needs the flush, and unmounting
 * is FatFs's only one. The shell's record of who mounted what is not updated.
 */
static void unmount_all(int64_t deadline_us)
{
    (void)deadline_us;      /* an unmount either succeeds or refuses at once */

    char path[ESPIX_PATH_MAX];

    /*
     * Index 0 every time: a successful unmount removes the entry, so the next
     * mount moves down into it. A refusal is not retried -- nothing about it is
     * going to change between here and the reset, and retrying would spin on the
     * same volume forever.
     */
    while (espix_fs_mount_at(0, path, sizeof(path)) == ESP_OK) {
        esp_err_t err = espix_fs_unmount_fat(path);

#if CONFIG_ESPIX_FS_EXT4
        if (err == ESP_ERR_NOT_FOUND) {
            err = espix_fs_unmount_ext(path);
        }
#endif

        if (err != ESP_OK) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "%s: not flushed (%s); it may need a filesystem check",
                       path, esp_err_to_name(err));
            break;
        }
    }
}
