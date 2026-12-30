/*
 * What is mounted where, and by whom.
 *
 * espix_fs routes paths to a mounted volume and knows nothing of USB; espix_usb has the
 * disks and knows nothing of paths. This is between them: it finds the volume a device's
 * name means, makes the view of its partition, and gives both back when the mount goes.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_mount.h"
#include "espix_mount_priv.h"
#include "espix_usb.h"

#define TAG "mount"

typedef struct {
    espix_fs_mount_t      m;            /* its path is empty in a free one */
    esp_blockdev_handle_t disk;         /* espix_usb's, with a reference */
    esp_blockdev_handle_t view;         /* of the volume on it, read-only if the mount is */
    uint64_t              start, size;
    uint16_t              user;
} volume_t;

/* espix_usb holds a lock of its own when it says a disk has gone, so none of its calls that take it are made with ours. */
static SemaphoreHandle_t s_lock;
static volume_t          s_volumes[ESPIX_FS_MAX_MOUNTS];

static int err_of(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                return 0;
    case ESP_ERR_INVALID_STATE: return -EBUSY;
    case ESP_ERR_NOT_FOUND:
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_INVALID_SIZE:  return -EINVAL;
    case ESP_ERR_NO_MEM:        return -ENOMEM;
    case ESP_ERR_NOT_SUPPORTED: return -EROFS;
    default:                    return -EIO;
    }
}

/* ------------------------------------------------------------------ */
/* One volume                                                          */
/* ------------------------------------------------------------------ */

/* The disk or partition at `path` in /dev, with a reference to the disk. */
static int volume_find(const char *path, volume_t *v)
{
    char        real[ESPIX_PATH_MAX];
    struct stat st;
    if (espix_fs_real(path, real, sizeof(real)) != 0 || stat(real, &st) != 0) {
        return -errno;
    }
    if (!S_ISBLK(st.st_mode)) {
        return -ENOTBLK;
    }
    const char *const name = strrchr(real, '/') + 1;

    espix_usb_dev_t *const devs = espix_malloc(sizeof(*devs) * ESPIX_USB_MAX_DEVS);
    if (devs == NULL) {
        return -ENOMEM;
    }
    const size_t n = espix_usb_devlist(devs, ESPIX_USB_MAX_DEVS);
    int r = -ENOENT;

    for (size_t i = 0; i < n && r != 0; i++) {
        const char *type = NULL;
        if (strcmp(devs[i].name, name) == 0) {
            type = devs[i].fstype;
            v->start = 0;
            v->size  = devs[i].size;
        }
        for (size_t j = 0; j < devs[i].nparts && type == NULL; j++) {
            const espix_usb_part_t *const p = &devs[i].parts[j];
            if (strcmp(p->name, name) == 0) {
                type = p->fstype;
                v->start = p->start;
                v->size  = p->size;
            }
        }
        if (type != NULL) {
            strlcpy(v->m.dev, name, sizeof(v->m.dev));
            strlcpy(v->m.type, type, sizeof(v->m.type));
            v->disk = espix_usb_dev_blockdev(devs[i].name);
            r = 0;
        }
    }
    free(devs);
    return (r == 0 && v->disk == NULL) ? -ENXIO : r;
}

/* A program that asks for ext4 may have ext2 and ext3 too, as with Linux's driver. */
static int type_check(const char *want, const char *has)
{
    const bool ext = espix_usb_fstype_is_ext(has);
    if (has[0] == '\0') {
        return -EINVAL;
    }
    if (!espix_fs_has_type(ext ? "ext4" : has)) {
        return (want == NULL) ? -ENODEV : -EINVAL;
    }
    if (want == NULL || strcmp(want, has) == 0 || (ext && strcmp(want, "ext4") == 0)) {
        return 0;
    }
    return -EINVAL;
}

static int volume_mount(volume_t *v)
{
    const bool ro  = (v->m.flags & ESPIX_FS_RDONLY) != 0;
    esp_err_t  err = ESP_OK;

#if CONFIG_ESPIX_FS_EXT4
    /* A journal is replayed for a read-only mount too, as Linux does, through a view that can write. */
    if (ro && espix_usb_fstype_is_ext(v->m.type)) {
        err = espix_fs_partition_view(v->disk, v->start, v->size, false, &v->view);
        if (err == ESP_OK) {
            err = espix_fs_ext_replay(v->m.path, v->view);
            v->view->ops->release(v->view);
        }
    }
#endif
    if (err == ESP_OK) {
        err = espix_fs_partition_view(v->disk, v->start, v->size, ro, &v->view);
    }
    if (err != ESP_OK) {
        return err_of(err);
    }

#if CONFIG_ESPIX_FS_EXT4
    if (espix_usb_fstype_is_ext(v->m.type)) {
        err = espix_fs_mount_ext(&v->m, v->view);
    } else
#endif
    {
        err = espix_fs_mount_fat(&v->m, v->view);
    }
    if (err != ESP_OK) {
        v->view->ops->release(v->view);
    }
    return err_of(err);
}

static int volume_unmount(volume_t *v)
{
    esp_err_t err;
#if CONFIG_ESPIX_FS_EXT4
    if (espix_usb_fstype_is_ext(v->m.type)) {
        err = espix_fs_unmount_ext(v->m.path);
    } else
#endif
    {
        err = espix_fs_unmount_fat(v->m.path);
    }
    if (err == ESP_OK) {
        v->view->ops->release(v->view);
    }
    return err_of(err);
}

static void volume_forget(volume_t *v)
{
    espix_usb_dev_blockdev_put(v->disk);
    *v = (volume_t){ 0 };
}

/* ------------------------------------------------------------------ */
/* mount and umount                                                    */
/* ------------------------------------------------------------------ */

/* What espix itself has in the namespace, which stays there. */
typedef struct {
    const char *path, *type;
} fixed_t;

static const fixed_t *fixed(const char *path)
{
    static const fixed_t s_fixed[] = {
        { "/", "littlefs" }, { "/dev", "devtmpfs" }, { "/proc", "proc" }, { "/run", "tmpfs" }, { "/sys", "sysfs" },
    };
    for (size_t i = 0; i < sizeof(s_fixed) / sizeof(s_fixed[0]); i++) {
        if (strcmp(path, s_fixed[i].path) == 0) {
            return &s_fixed[i];
        }
    }
    return NULL;
}

static uint32_t flags_for(const espix_mount_opts_t *o, uint32_t dflt, uint16_t user)
{
    return (o->flags & o->said) | (dflt & ~o->said) | ((user != 0) ? ESPIX_FS_NOSUID : 0);
}

static volume_t *mounted_at(const char *path)
{
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_volumes[i].m.path[0] != '\0' && strcmp(s_volumes[i].m.path, path) == 0) {
            return &s_volumes[i];
        }
    }
    return NULL;
}

/* The path without links, which is what a mount is recorded by; as it is when its volume can no longer say. */
static void real_path(const char *path, char out[ESPIX_PATH_MAX])
{
    if (espix_fs_real(path, out, ESPIX_PATH_MAX) != 0) {
        strlcpy(out, path, ESPIX_PATH_MAX);
    }
}

static int remount_root(const espix_mount_opts_t *o)
{
    const espix_fs_root_t root = espix_fs_root_state();
    if (o->flags & o->said & ~ESPIX_FS_RDONLY) {
        return -EINVAL;
    }
    errno = EIO;
    const esp_err_t err = espix_fs_remount_root(flags_for(o, (root == ESPIX_FS_ROOT_RO) ? ESPIX_FS_RDONLY : 0, 0) != 0);
    return (err == ESP_FAIL) ? -errno : err_of(err);
}

/* An unmount and a mount, so refused while something is open; what it cannot be, it is mounted as before. */
static int remount(volume_t *v, const espix_mount_opts_t *o)
{
    const espix_fs_mount_t was = v->m;
    espix_fs_mount_t       now = was;

    now.flags = flags_for(o, was.flags, v->user);
    if (now.flags == was.flags) {
        return 0;
    }
    int r = volume_unmount(v);
    if (r != 0) {
        return r;
    }
    v->m = now;
    r = volume_mount(v);
    if (r != 0) {
        v->m = was;
        if (volume_mount(v) != 0) {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: will not mount again; unmounted", was.path);
            volume_forget(v);
        }
    }
    return r;
}

static int mount_volume(volume_t *v, const espix_mount_opts_t *o)
{
    volume_t *slot = NULL;
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_volumes[i].m.path[0] == '\0') {
            slot = &s_volumes[i];
        } else if (strcmp(s_volumes[i].m.path, v->m.path) == 0 || strcmp(s_volumes[i].m.dev, v->m.dev) == 0) {
            return -EBUSY;
        }
    }
    if (slot == NULL) {
        return -ENOMEM;
    }
    int r = type_check(o->type, v->m.type);
    if (r == 0) {
        /* Writes to ext go through lwext4's experimental extent code, so they are for who asks. */
        v->m.flags = flags_for(o, espix_usb_fstype_is_ext(v->m.type) ? ESPIX_FS_RDONLY : 0, v->user);
        r = volume_mount(v);
    }
    if (r == 0) {
        *slot = *v;
    }
    return r;
}

int espix_mount(const char *dev, const char *path, const espix_mount_opts_t *o, uint16_t by)
{
    char        real[ESPIX_PATH_MAX];
    struct stat st;
    int         r;

    real_path(path, real);
    if (o->remount) {
        if (strcmp(real, "/") == 0) {
            return (by != 0) ? -EPERM : remount_root(o);
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        volume_t *const v = mounted_at(real);
        r = (v == NULL) ? -EINVAL : (by != 0 && v->user != by) ? -EPERM : remount(v, o);
        xSemaphoreGive(s_lock);
        return r;
    }

    if (stat(real, &st) != 0) {
        return -errno;
    }
    if (!S_ISDIR(st.st_mode)) {
        return -ENOTDIR;
    }
    uint16_t owner = 0;
    espix_fs_owner(real, NULL, &owner, NULL);
    if (by != 0 && (owner != by || o->owned)) {
        return -EPERM;
    }
    /* To ask for /proc again changes nothing, as on Linux. */
    const fixed_t *const f = fixed(real);
    if (f != NULL) {
        return (o->type != NULL && strcmp(o->type, f->type) == 0) ? 0 : -EBUSY;
    }
    if (o->type != NULL && !espix_fs_has_type(o->type)) {
        return -ENODEV;
    }

    volume_t v = { .user = o->user, .m = { .uid = o->uid, .gid = o->gid, .fmask = o->fmask, .dmask = o->dmask } };
    if (strlcpy(v.m.path, real, sizeof(v.m.path)) >= sizeof(v.m.path)) {
        return -ENAMETOOLONG;
    }
    r = volume_find(dev, &v);
    if (r != 0) {
        return r;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    r = mount_volume(&v, o);
    xSemaphoreGive(s_lock);
    if (r != 0) {
        espix_usb_dev_blockdev_put(v.disk);
    }
    return r;
}

int espix_umount(const char *path, uint16_t by)
{
    char        real[ESPIX_PATH_MAX];
    struct stat st;

    real_path(path, real);
    if (fixed(real) != NULL) {
        return (by != 0) ? -EPERM : -EBUSY;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    volume_t *const v = mounted_at(real);
    int r = (v != NULL) ? ((by != 0 && v->user != by) ? -EPERM : 0) : (stat(real, &st) != 0) ? -errno : -EINVAL;

    const size_t len = strlen(real);
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS && r == 0; i++) {
        if (strncmp(s_volumes[i].m.path, real, len) == 0 && s_volumes[i].m.path[len] == '/') {
            r = -EBUSY;         /* another is mounted on it */
        }
    }
    if (r == 0) {
        r = volume_unmount(v);
    }
    if (r == 0) {
        volume_forget(v);
    }
    xSemaphoreGive(s_lock);
    return r;
}

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

static bool number(const char *digits, int base, unsigned long max, uint16_t *out)
{
    char *end = NULL;
    const unsigned long n = strtoul(digits, &end, base);
    if (end == digits || *end != '\0' || n > max) {
        return false;
    }
    *out = (uint16_t)n;
    return true;
}

bool espix_mount_option(espix_mount_opts_t *o, const char *opt)
{
    static const struct {
        const char *name;
        uint32_t    flag;
        bool        on;
    } s_options[] = {
        { "ro", ESPIX_FS_RDONLY, true },     { "rw", ESPIX_FS_RDONLY, false },
        { "nosuid", ESPIX_FS_NOSUID, true }, { "suid", ESPIX_FS_NOSUID, false },
        { "noexec", ESPIX_FS_NOEXEC, true }, { "exec", ESPIX_FS_NOEXEC, false },
        /* So already: no device on a volume works, and a read leaves no time. */
        { "defaults", 0, false },            { "nodev", 0, false },
        { "noatime", 0, false },             { "nodiratime", 0, false },
        { "relatime", 0, false },
    };
    for (size_t i = 0; i < sizeof(s_options) / sizeof(s_options[0]); i++) {
        if (strcmp(opt, s_options[i].name) == 0) {
            o->said |= s_options[i].flag;
            o->flags = s_options[i].on ? (o->flags | s_options[i].flag) : (o->flags & ~s_options[i].flag);
            return true;
        }
    }
    if (strcmp(opt, "remount") == 0) {
        o->remount = true;
        return true;
    }
    if (strncmp(opt, "uid=", 4) == 0 || strncmp(opt, "gid=", 4) == 0) {
        o->owned = true;
        return number(opt + 4, 10, UINT16_MAX - 1, (opt[0] == 'u') ? &o->uid : &o->gid);
    }
    if (strncmp(opt, "umask=", 6) == 0) {
        const bool ok = number(opt + 6, 8, 0777, &o->fmask);
        o->dmask = o->fmask;
        return ok;
    }
    return (strncmp(opt, "fmask=", 6) == 0) ? number(opt + 6, 8, 0777, &o->fmask)
         : (strncmp(opt, "dmask=", 6) == 0) ? number(opt + 6, 8, 0777, &o->dmask) : false;
}

const char *espix_mount_options(espix_mount_opts_t *o, char *list)
{
    char *rest = NULL;
    for (char *opt = strtok_r(list, ",", &rest); opt != NULL; opt = strtok_r(NULL, ",", &rest)) {
        if (!espix_mount_option(o, opt)) {
            return opt;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Disks coming and going, and shutdown                                */
/* ------------------------------------------------------------------ */

/*
 * Before the USB stack takes the block device back. What still has a file open keeps its
 * place, answering EIO, until that is closed and someone unmounts it.
 */
static void disk_gone(const espix_usb_dev_t *disk)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        volume_t *const v = &s_volumes[i];
        /* A partition is its disk's name and a number. */
        if (v->m.path[0] != '\0' && strncmp(v->m.dev, disk->name, strlen(disk->name)) == 0) {
            (void)espix_fs_mount_dead(v->m.path);
            if (volume_unmount(v) == 0) {
                volume_forget(v);
            }
        }
    }
    xSemaphoreGive(s_lock);
}

/* A disk and its partitions are in /dev while it is attached. */
static void usb_disk(const espix_usb_dev_t *disk, bool attached)
{
    if (!attached) {
        disk_gone(disk);
    }
    for (size_t i = 0; i <= disk->nparts; i++) {
        const char *const name = (i == 0) ? disk->name : disk->parts[i - 1].name;
        if (attached) {
            (void)espix_dev_register_block(name, (i == 0) ? disk->size : disk->parts[i - 1].size);
        } else {
            espix_dev_unregister_block(name);
        }
    }
    if (attached) {
        espix_fstab_apply(disk);
    }
}

/* The root is LittleFS, which a reset does not hurt; these have caches to write out. */
static void unmount_all(int64_t deadline_us)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(espix_shutdown_remaining_ms(deadline_us))) != pdTRUE) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "a mount is under way; nothing was unmounted");
        return;
    }
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        volume_t *const v = &s_volumes[i];
        if (v->m.path[0] == '\0') {
            continue;
        }
        const int r = volume_unmount(v);
        if (r == 0) {
            volume_forget(v);
        } else {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: not flushed (%s); it may need a filesystem check", v->m.path, strerror(-r));
        }
    }
    xSemaphoreGive(s_lock);
}

esp_err_t espix_mount_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    espix_usb_set_dev_hook(usb_disk);
    return espix_shutdown_add(ESPIX_SHUTDOWN_STORAGE, unmount_all, "storage");
}
