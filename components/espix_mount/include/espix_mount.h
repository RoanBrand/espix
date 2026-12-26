/*
 * Mounting a USB volume: the rules for who may mount what where, and the record of
 * what is. The one way in for the mount command, /etc/fstab and a program's mount().
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "espix_fs.h"

typedef struct {
    const char *type;       /* the filesystem it has to be, or NULL for any */
    uint32_t    flags;      /* ESPIX_FS_*, for the bits in `said`; the others keep their default */
    uint32_t    said;
    bool        remount;    /* new flags for what is mounted there, and nothing else */
    bool        owned;      /* uid= or gid= was given, which only root may */
    /* For a filesystem that keeps no owners or modes: whose its files are, and what 0777 loses (umask=). */
    uint16_t    uid, gid;
    uint16_t    fmask, dmask;
    uint16_t    user;       /* who may unmount it besides root; not root: it is nosuid */
} espix_mount_opts_t;

/* Follows the USB port, so before it starts. */
esp_err_t espix_mount_init(void);

/*
 * Mount the volume `dev` ("/dev/sda1") at a directory. `by` is root or the directory's owner.
 * An ext volume is read-only unless `o` says otherwise.
 *
 * 0, or a negative errno:
 *   ENOENT, ENOTDIR   no such device or directory
 *   EPERM             not `by`'s to do
 *   EBUSY             one of the two is in use by a mount
 *   ENOTBLK           `dev` is not a device
 *   ENODEV            no driver for this filesystem
 *   EINVAL            not the filesystem asked for, or none espix knows; or nothing there to remount
 *   EROFS             the volume can only be mounted read-only
 *   ENOMEM            no more volumes, or no memory
 */
int espix_mount(const char *dev, const char *path, const espix_mount_opts_t *o, uint16_t by);

/* The same: EINVAL when nothing is mounted at `path`, EBUSY while something on it is open. */
int espix_umount(const char *path, uint16_t by);

/* One option as mount(8) and /etc/fstab write it; false for one espix does not know. */
bool espix_mount_option(espix_mount_opts_t *o, const char *opt);
/* A comma-separated list of them, which is cut up: the first unknown one, or NULL. */
const char *espix_mount_options(espix_mount_opts_t *o, char *list);
