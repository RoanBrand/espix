/*
 * Block devices: lsblk, blkid, mount, umount and mkfs.
 *
 * The first two describe the storage the USB host found: which device, how big,
 * which filesystems are on it, and, for the ones espix has no driver for, saying
 * so rather than staying silent.
 *
 * The other two are the words around espix_mount() and espix_umount(), which have the rules.
 *
 * All of them exist in a build without the USB host, and explain
 * themselves. A command that vanishes when an option is off leaves the user
 * comparing their device against documentation and guessing.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "sdkconfig.h"

#include "esp_heap_caps.h"

#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_mount.h"
#include "espix_proc.h"
#include "espix_shell.h"
#include "espix_usb.h"

#define TAG "blk"

#define LSBLK_USAGE  "usage: lsblk [disk]\n"
#define BLKID_USAGE  "usage: blkid [device]...\n"
#define MOUNT_USAGE \
    "usage: mount [-t type] [-o ro|rw,uid=<id>,gid=<id>,umask=<octal>,nosuid,noexec] [device directory]\n" \
    "       mount -o remount,ro|rw directory\n"
#define UMOUNT_USAGE "usage: umount path|device...\n"
#define MKFS_USAGE   "usage: mkfs [-F] " ESPIX_FS_ROOT_PARTITION "\n"

/*
 * Column widths. NAME and FSTYPE are measured per listing, the way `ls` measures
 * its columns: a stick with one FAT partition should not be laid out for a disk
 * full of Linux partitions, and a table whose widths change halfway down is
 * unreadable. SIZE and TYPE are fixed because the formatter's widest output
 * bounds them -- "1024T" and its one-decimal form are the ceiling now that the
 * unit table reaches T, and "part" is four.
 */
#define LSBLK_SIZE_W   7
#define LSBLK_TYPE_W   4
#define SIZE_CELL_MAX  16
#define FSTYPE_CELL_MAX (ESPIX_USB_FSTYPE_MAX + 16)

/*
 * The disabled-feature convention from espix_net's `usb`: the command stays and
 * answers the question. The role is a build-time choice, so this is not a
 * failure to report, it is which image this is.
 */
static int no_host(espix_session_t *s, const char *cmd)
{
    espix_eprintf(s, "%s: usb host was not built into this image "
                    "(CONFIG_ESPIX_USB_ROLE_HOST)\n", cmd);
    return 1;
}

/* The device table, or a report of why there is none. */
static size_t attached(espix_session_t *s, const char *cmd, espix_usb_dev_t *out)
{
    if (!espix_usb_present()) {
        espix_eprintf(s, "%s: usb host is not running; dmesg will say why\n", cmd);
        return 0;
    }
    return espix_usb_devlist(out, ESPIX_USB_MAX_DEVS);
}

/*
 * The FSTYPE cell of a disk row: the filesystem on the disk itself when it has
 * one (a superfloppy -- no partition table, sector 0 is the filesystem's boot
 * sector), otherwise empty, or the word for a sector 0 that could not be read.
 */
static void disk_fstype_cell(const espix_usb_dev_t *d, char *out, size_t out_len)
{
    if (d->fstype[0] != '\0') {
        snprintf(out, out_len, "%s%s", d->fstype,
                 d->foreign ? " (unsupported)" : "");
        return;
    }
    snprintf(out, out_len, "%s", d->table_read ? "" : "unreadable");
}

/*
 * The FSTYPE cell of a partition row: the name the partition table gives, plus
 * the marker that says espix has no driver for it. Naming it is most of the point
 * of this command existing before mounting does; leaving the column blank would
 * read as an empty partition.
 */
static void fstype_cell(const espix_usb_part_t *p, char *out, size_t out_len)
{
    if (p->foreign && p->fstype[0] != '\0') {
        snprintf(out, out_len, "%s (unsupported)", p->fstype);
    } else {
        snprintf(out, out_len, "%s", p->fstype);
    }
}

/*
 * One lsblk row. The name is padded by hand rather than with %-*s, because
 * printf counts bytes and the tree characters are three bytes for one column
 * each -- left to printf, every partition row would start two columns early.
 */
static void row(espix_session_t *s, int name_w, int fstype_w, const char *tree,
                const char *name, const char *size, const char *type,
                const char *fstype, const char *label)
{
    const int cols = (int)(strlen(tree) / 3 + strlen(name));

    espix_printf(s, "%s%s%*s %-*s %-*s %-*s %s\n",
                 tree, name, name_w - cols, "",
                 LSBLK_SIZE_W, size, LSBLK_TYPE_W, type, fstype_w, fstype,
                 label);
}

/* Widest of two, for the measuring pass. */
static int wider(int a, size_t b)
{
    return (b > (size_t)a) ? (int)b : a;
}

static int cmd_lsblk(espix_session_t *s, int argc, char **argv)
{
    const char *want = NULL;

    if (!espix_usb_host_built()) {
        return no_host(s, "lsblk");
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            espix_eprintf(s, "lsblk: unknown option '%s'\n" LSBLK_USAGE, argv[i]);
            return 1;
        }
        if (want != NULL) {
            espix_eprintf(s, "lsblk: %s: one device at a time\n" LSBLK_USAGE,
                          argv[i]);
            return 1;
        }
        want = argv[i];
    }

    /*
     * On the heap, not the stack: four of these are about 2.6KB, and none of it
     * scales with what the listing prints -- it is the device table, which has a
     * fixed ceiling. A command task is sized for its own frames and for the
     * buffers it declares; a structure this size is not a frame.
     */
    espix_usb_dev_t *devs = heap_caps_malloc(sizeof(espix_usb_dev_t) * ESPIX_USB_MAX_DEVS,
                                             MALLOC_CAP_8BIT);
    if (devs == NULL) {
        espix_eprintf(s, "lsblk: no memory for the device table\n");
        return 1;
    }
    const size_t n = attached(s, "lsblk", devs);

    /*
     * Measure before printing. The name column has to hold the tree as well as
     * the name -- two display columns, six bytes -- and the filesystem column has
     * to hold the longest cell in this listing, marker included.
     */
    int name_w = (int)strlen("NAME");
    int fstype_w = (int)strlen("FSTYPE");
    size_t matched = 0;
    char cell[FSTYPE_CELL_MAX];

    for (size_t i = 0; i < n; i++) {
        if (want != NULL && strcmp(want, devs[i].name) != 0) {
            continue;
        }
        matched++;

        name_w = wider(name_w, strlen(devs[i].name));
        disk_fstype_cell(&devs[i], cell, sizeof(cell));
        fstype_w = wider(fstype_w, strlen(cell));

        for (size_t j = 0; j < devs[i].nparts; j++) {
            name_w = wider(name_w, 2 + strlen(devs[i].parts[j].name));
            fstype_cell(&devs[i].parts[j], cell, sizeof(cell));
            fstype_w = wider(fstype_w, strlen(cell));
        }
    }

    if (matched == 0) {
        if (want != NULL) {
            espix_eprintf(s, "lsblk: %s: no such device\n", want);
            free(devs);
            return 1;
        }
        /* Nothing attached is an answer, not a failure: lsblk prints nothing for
         * it, and so does this. */
        free(devs);
        return 0;
    }

    row(s, name_w, fstype_w, "", "NAME", "SIZE", "TYPE", "FSTYPE", "LABEL");

    for (size_t i = 0; i < n; i++) {
        if (want != NULL && strcmp(want, devs[i].name) != 0) {
            continue;
        }

        char size[SIZE_CELL_MAX];
        char disk_fstype[FSTYPE_CELL_MAX];
        espix_cmd_size(size, sizeof(size), devs[i].size, true);
        disk_fstype_cell(&devs[i], disk_fstype, sizeof(disk_fstype));

        /*
         * The disk's label is the product string it calls itself by -- unless the
         * disk *is* a filesystem, in which case its volume label is the useful
         * name and the product is already in `blkid` and dmesg.
         */
        row(s, name_w, fstype_w, "", devs[i].name, size, "disk", disk_fstype,
            devs[i].label[0] != '\0' ? devs[i].label : devs[i].product);

        for (size_t j = 0; j < devs[i].nparts; j++) {
            const espix_usb_part_t *p = &devs[i].parts[j];
            char part_size[SIZE_CELL_MAX];
            char fstype[FSTYPE_CELL_MAX];

            espix_cmd_size(part_size, sizeof(part_size), p->size, true);
            fstype_cell(p, fstype, sizeof(fstype));

            /* The tree, the way lsblk draws it: every partition but the last
             * gets a tee, the last a corner. */
            row(s, name_w, fstype_w,
                (j + 1 == devs[i].nparts) ? "\u2514\u2500" : "\u251c\u2500",
                p->name, part_size, "part", fstype, p->label);
        }

        /*
         * A note rather than a column: it describes the whole table, not the row
         * above it, and the listing has no room for a flag that is false almost
         * always. The alternative -- printing fewer rows and saying nothing -- is
         * what this exists to stop.
         */
        if (devs[i].table_skipped) {
            espix_printf(s, "%s: entries not shown (an unnameable type, or an "
                            "entry outside the device)\n", devs[i].name);
        }
    }

    free(devs);
    return 0;
}

/* One key="value" pair, or nothing when the value is unknown: blkid omits what
 * it cannot determine, and an empty string is not a determination. */
static void kv(espix_session_t *s, const char *key, const char *value)
{
    if (value != NULL && value[0] != '\0') {
        espix_printf(s, " %s=\"%s\"", key, value);
    }
}

static void kv_num(espix_session_t *s, const char *key, uint64_t value)
{
    espix_printf(s, " %s=\"%llu\"", key, (unsigned long long)value);
}

/* VID and PID are hex everywhere else that prints them, so they are hex here. */
static void kv_hex(espix_session_t *s, const char *key, uint16_t value)
{
    espix_printf(s, " %s=\"%04x\"", key, value);
}

/* Does this device answer to this name -- its own, or one of its partitions? */
static bool dev_named(const espix_usb_dev_t *d, const char *name)
{
    if (strcmp(d->name, name) == 0) {
        return true;
    }
    for (size_t j = 0; j < d->nparts; j++) {
        if (strcmp(d->parts[j].name, name) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * blkid: the machine-readable view, one line per disk and per partition.
 *
 * Unlike Linux's blkid, TYPE on a whole-disk line reads "disk": there is no
 * filesystem to name there, and inventing one for a partition table would be
 * worse than saying what it is. Everything else follows blkid's KEY="value"
 * shape, and a key with no known value is left out rather than printed empty.
 */
/*
 * A device operand in the form the block layer names things: `sda1`, whether it
 * was written that way or as `/dev/sda1`.
 *
 * Both spellings are in use everywhere else, and the /dev names are what a user
 * sees in `ls /dev` -- which is where the name of a stick is looked up from in
 * the first place. Accepting only one of them would mean remembering which, and
 * the argument is already known to be a device rather than a path, so there is
 * nothing to confuse it with.
 */
static const char *dev_operand(const char *arg, char *buf, size_t len)
{
    if (strncmp(arg, "/dev/", 5) == 0) {
        strlcpy(buf, arg + 5, len);
        return buf;
    }
    return arg;
}

static int cmd_blkid(espix_session_t *s, int argc, char **argv)
{
    if (!espix_usb_host_built()) {
        return no_host(s, "blkid");
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            espix_eprintf(s, "blkid: unknown option '%s'\n" BLKID_USAGE, argv[i]);
            return 1;
        }
    }

    /*
     * On the heap, not the stack: the table is four espix_usb_dev_t, about
     * 3.5 KB, and a command task is sized for its frames rather than for a
     * buffer whose size is known. lsblk already does this; the same array on the
     * stack is most of what kept this command's task at 10240.
     */
    espix_usb_dev_t *devs = heap_caps_malloc(sizeof(espix_usb_dev_t) * ESPIX_USB_MAX_DEVS,
                                             MALLOC_CAP_8BIT);
    if (devs == NULL) {
        espix_eprintf(s, "blkid: no memory for the device table\n");
        return 1;
    }
    const size_t n = attached(s, "blkid", devs);
    int status = 0;

    /* An operand that names nothing is a mistake to report: printing fewer lines
     * than asked and exiting 0 is the kind of answer a script believes. */
    for (int a = 1; a < argc; a++) {
        bool found = false;

        char devbuf[ESPIX_USB_NAME_MAX];
        const char *want = dev_operand(argv[a], devbuf, sizeof(devbuf));

        for (size_t i = 0; i < n && !found; i++) {
            found = dev_named(&devs[i], want);
        }
        if (!found) {
            espix_eprintf(s, "blkid: %s: no such device\n", want);
            status = 1;
        }
    }

    for (size_t i = 0; i < n; i++) {
        /* With no operand, every row. With operands, the rows they name:
         * `blkid sda1` prints that partition alone, because the value is what was
         * asked for rather than the tree. */
        bool disk_wanted = (argc == 1);
        bool part_wanted = (argc == 1);

        for (int a = 1; a < argc; a++) {
            char devbuf[ESPIX_USB_NAME_MAX];
            const char *want = dev_operand(argv[a], devbuf, sizeof(devbuf));

            if (strcmp(want, devs[i].name) == 0) {
                disk_wanted = true;
            }
            for (size_t j = 0; j < devs[i].nparts; j++) {
                if (strcmp(want, devs[i].parts[j].name) == 0) {
                    part_wanted = true;
                }
            }
        }
        if (!disk_wanted && !part_wanted) {
            continue;
        }

        if (disk_wanted) {
            /* TYPE is the filesystem when the disk itself is one (a superfloppy
             * with no partition table); otherwise there is no filesystem to name
             * and "disk" is the honest value. */
            espix_printf(s, "%s: TYPE=\"%s\"", devs[i].name,
                         devs[i].fstype[0] != '\0' ? devs[i].fstype : "disk");
            kv(s, "PRODUCT", devs[i].product);
            kv(s, "MANUFACTURER", devs[i].manufacturer);
            kv(s, "SERIAL", devs[i].serial);
            kv(s, "LABEL", devs[i].label);
            kv(s, "UUID", devs[i].uuid);
            /* PTUUID is the table's own identifier, which is the left half of a
             * PARTUUID: printed so a rule's value is read rather than guessed. */
            if (devs[i].disk_id != 0) {
                char ptuuid[16];
                snprintf(ptuuid, sizeof(ptuuid), "%08x",
                         (unsigned)devs[i].disk_id);
                kv(s, "PTUUID", ptuuid);
            }
            kv_hex(s, "VID", devs[i].id_vendor);
            kv_hex(s, "PID", devs[i].id_product);
            kv_num(s, "SIZE", devs[i].size);
            /* A flag rather than a value, so not through kv(): this says the
             * partition list beside it is not the whole table, which a script
             * reading only sda1..sda4 would otherwise never learn. */
            if (devs[i].table_skipped) {
                espix_printf(s, " SKIPPED=\"1\"");
            }
            espix_printf(s, "\n");
        }

        for (size_t j = 0; j < devs[i].nparts; j++) {
            const espix_usb_part_t *p = &devs[i].parts[j];
            bool named = false;

            /*
             * Through dev_operand(), not argv[a] directly. `blkid /dev/sda1` has
             * to select that partition, and comparing the raw argument against a
             * name like "sda1" selected nothing at all -- no line, no error, exit
             * 0, because the validation pass above had normalised the operand and
             * accepted it. The disk branch below normalises for the same reason.
             */
            for (int a = 1; a < argc; a++) {
                char devbuf[ESPIX_USB_NAME_MAX];
                const char *want = dev_operand(argv[a], devbuf, sizeof(devbuf));
                named = named || strcmp(want, p->name) == 0;
            }
            if (argc > 1 && !named) {
                continue;
            }

            espix_printf(s, "%s: TYPE=\"%s\"", p->name,
                         p->fstype[0] != '\0' ? p->fstype : "unknown");
            kv(s, "LABEL", p->label);
            kv(s, "UUID", p->uuid);
            kv(s, "PARTUUID", p->partuuid);
            kv_num(s, "START", p->start);
            kv_num(s, "SIZE", p->size);
            espix_printf(s, "\n");
        }
    }

    free(devs);
    return status;
}

/* ------------------------------------------------------------------ */
/* Mounting                                                            */
/* ------------------------------------------------------------------ */

static void list_mounts(espix_session_t *s)
{
    const espix_fs_root_t root = espix_fs_root_state();
    if (root != ESPIX_FS_ROOT_ABSENT) {
        espix_printf(s, "%s on / type littlefs%s\n", ESPIX_FS_ROOT_PARTITION, root == ESPIX_FS_ROOT_RO ? " (ro)" : "");
    }
    espix_fs_mount_t m;
    for (size_t i = 0; espix_fs_mount_info(i, &m) == ESP_OK; i++) {
        /* One name for the two FAT has: which of them a volume is, is the volume's business. */
        const bool fat = strcmp(m.type, "vfat") == 0 || strcmp(m.type, "exfat") == 0;
        char flags[24];
        espix_printf(s, "%s on %s type %s", m.dev, m.path, fat ? "fat" : m.type);
        if (m.flags != 0) {
            espix_printf(s, " (%s)", espix_fs_flag_names(m.flags, flags));
        }
        espix_printf(s, "\n");
    }
}

/* What a refusal means here; NULL for one that strerror() says well enough. */
static const char *mount_why(int err, const espix_mount_opts_t *o)
{
    switch (err) {
    case EPERM:  return o->owned ? "uid= and gid= are root's to use" : "only the directory's owner or root can mount there";
    case EBUSY:  return o->remount ? "busy: a file or directory is open on it" : "the device or the directory is in use by a mount";
    case ENODEV: return "its filesystem is not supported (lsblk names it)";
    case EINVAL: return o->remount        ? "not mounted, or not an option for it"
                      : (o->type != NULL) ? "not a filesystem of that type" : "no filesystem espix can read";
    case EROFS:  return "it cannot be written, only mounted with -o ro (dmesg says why)";
    case ENOMEM: return "no more volumes, or out of memory";
    case EIO:    return "it could not be read; dmesg says more";
    default:     return NULL;
    }
}

static int cmd_mount(espix_session_t *s, int argc, char **argv)
{
    if (argc == 1) {
        list_mounts(s);
        return 0;
    }

    const uint16_t     uid = (s != NULL) ? s->uid : 0, gid = (s != NULL) ? s->gid : 0;
    const uint16_t     mask = (uint16_t)espix_proc_umask();
    espix_mount_opts_t o    = { .uid = uid, .gid = gid, .fmask = mask, .dmask = mask, .user = uid };
    const char        *arg[2];
    int                n = 0;

    for (int i = 1; i < argc; i++) {
        const bool takes = strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "-t") == 0;
        if (takes ? i + 1 == argc : (argv[i][0] == '-' || n == 2)) {
            espix_eprintf(s, MOUNT_USAGE);
            return 1;
        }
        if (!takes) {
            arg[n++] = argv[i];
        } else if (argv[i++][1] == 't') {
            o.type = argv[i];
        } else {
            const char *const unknown = espix_mount_options(&o, argv[i]);
            if (unknown != NULL) {
                espix_eprintf(s, "mount: -o %s: not an option espix knows, or not a number\n", unknown);
                return 1;
            }
        }
    }
    /* A mount to change is named by its directory, with or without its device. */
    if (n != 2 && !(o.remount && n == 1)) {
        espix_eprintf(s, MOUNT_USAGE);
        return 1;
    }
    if (!o.remount && !espix_usb_host_built()) {
        return no_host(s, "mount");
    }

    char dev[ESPIX_PATH_MAX], path[ESPIX_PATH_MAX];
    snprintf(dev, sizeof(dev), "%s%s", (arg[0][0] == '/') ? "" : "/dev/", arg[0]);
    if (!espix_cmd_path(s, arg[n - 1], path, sizeof(path))) {
        return 1;
    }
    const int err = -espix_mount(dev, path, &o, uid);
    if (err == 0) {
        return 0;
    }
    struct stat st;
    if (err == ENOENT && stat(path, &st) == 0) {
        espix_eprintf(s, "mount: %s: no such device\n", dev);
        return 1;
    }
    const bool of_path = o.remount || err == EPERM || err == ENOENT || err == ENOTDIR;
    const char *const why = mount_why(err, &o);
    espix_eprintf(s, "mount: %s: %s\n", of_path ? path : dev, (why != NULL) ? why : strerror(err));
    return 1;
}

/* One operand: a mount point, or the device mounted there. */
static int umount_one(espix_session_t *s, const char *arg)
{
    const uint16_t   uid = (s != NULL) ? s->uid : 0;
    char             path[ESPIX_PATH_MAX], devbuf[ESPIX_USB_NAME_MAX];
    const char      *dev = dev_operand(arg, devbuf, sizeof(devbuf));
    espix_fs_mount_t m;
    int              err = EINVAL;

    for (size_t i = 0; espix_fs_mount_info(i, &m) == ESP_OK && err == EINVAL; i++) {
        if (strcmp(m.dev, dev) == 0) {
            err = -espix_umount(m.path, uid);
        }
    }
    if (err == EINVAL) {
        if (!espix_cmd_path(s, arg, path, sizeof(path))) {
            return 1;
        }
        err = -espix_umount(path, uid);
    }
    if (err != 0) {
        espix_eprintf(s, "umount: %s: %s\n", arg,
                      (err == EINVAL || err == ENOENT) ? "not mounted"
                      : (err == EPERM)                 ? "only root or who mounted it can unmount it"
                      : (err == EBUSY)                 ? "busy -- a file is open on it" : strerror(err));
    }
    return (err == 0) ? 0 : 1;
}

/* Every operand is tried, and the status is 1 if one of them failed. */
static int cmd_umount(espix_session_t *s, int argc, char **argv)
{
    if (!espix_usb_host_built()) {
        return no_host(s, "umount");
    }
    if (argc < 2) {
        espix_eprintf(s, UMOUNT_USAGE);
        return 1;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        status |= umount_one(s, argv[i]);
    }
    return status;
}

/*
 * The one way espix formats its rootfs: on request, while it is not mounted
 * (emergency mode). Asks first unless the partition is blank or -F is given,
 * as mke2fs does when it finds a filesystem.
 */
static int cmd_mkfs(espix_session_t *s, int argc, char **argv)
{
    bool        force = false;
    const char *dev   = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-F") == 0) {
            force = true;
        } else if (argv[i][0] == '-' || dev != NULL) {
            espix_eprintf(s, MKFS_USAGE);
            return 2;
        } else {
            dev = argv[i];
        }
    }
    if (dev == NULL) {
        espix_eprintf(s, MKFS_USAGE);
        return 2;
    }
    if (s == NULL || s->uid != 0) {
        espix_eprintf(s, "mkfs: only root can format a partition\n");
        return 1;
    }
    if (strcmp(dev, ESPIX_FS_ROOT_PARTITION) != 0) {
        espix_eprintf(s, "mkfs: %s: only the rootfs partition, %s, can be "
                         "formatted\n", dev, ESPIX_FS_ROOT_PARTITION);
        return 1;
    }
    if (espix_fs_root_state() != ESPIX_FS_ROOT_ABSENT) {
        espix_eprintf(s, "mkfs: %s is mounted as /\n", dev);
        return 1;
    }
    if (!force && !espix_fs_partition_blank(dev)) {
        char ans[8];
        espix_printf(s, "%s holds a filesystem that will not mount; formatting "
                        "loses its files.\n", dev);
        if (s->read_line == NULL ||
            s->read_line(s, "Proceed anyway? [y/N] ", ans, sizeof(ans)) < 0) {
            espix_eprintf(s, "mkfs: no answer\n");
            return 1;
        }
        if (ans[0] != 'y' && ans[0] != 'Y') {
            espix_printf(s, "mkfs: cancelled\n");
            return 1;
        }
    }

    const esp_err_t err = espix_fs_mkfs(dev);
    if (err != ESP_OK) {
        espix_eprintf(s, "mkfs: %s: %s\n", dev, esp_err_to_name(err));
        return 1;
    }
    espix_printf(s, "%s: new littlefs; reboot to mount it\n", dev);
    return 0;
}

static espix_cmd_t s_blk_cmds[] = {
    { .name = "lsblk", .fn = cmd_lsblk,
      /* The MBR limitation belongs where someone will read it, which is the
       * command's own help rather than a document they have not opened. */
      /* Its device table is on the heap, so this is its own frames only. 4096
       * leaves room to spare; the canary is what says if it ever stops being
       * true. */
      .stack = 4096,
      .help = "list block devices and their filesystems (MBR and GPT)",
      .usage = "lsblk [disk]" },
    { .name = "blkid", .fn = cmd_blkid,
      /* The device table is on the heap now, so this covers the command's own
       * frames only: 2204 bytes measured with a stick attached, and 4096 leaves
       * room to spare. The canary is what says if that ever stops being true. */
      .stack = 4096,
      .help = "print a device's identity, filesystem, label and uuid",
      .usage = "blkid [device]..." },
    { .name = "mount", .fn = cmd_mount,
      /* The root-only rule belongs in the help: a user who is told why is not
       * left thinking the command is broken. */
      .help = "mount a USB volume (root, or the mount point's owner)",
      .usage = "mount [-t type] [-o options] [device directory] | "
               "mount -o remount,ro|rw directory",
      /* The device table is on the heap, so this is the command's own frames
       * plus lwext4's, which is the deepest path a command reaches. Measured
       * 2768 bytes mounting ext4 read-only and 3024 read-write; 6144 is double
       * that, for a filesystem whose mount call tree is deeper still.
       *
       * The old 12288 came from a 9556-byte reading taken while commands ran
       * inline on the session task, so it counted the shell's own frames too. */
      .stack = 6144 },
    { .name = "umount", .fn = cmd_umount,
      .help = "unmount a mounted filesystem (its mounter, or root)",
      .usage = "umount path|device...",
      /* Symmetric with mount but shallower: lwext4_umount measured 2524 bytes
       * read-only and 2704 read-write, and 4096 still leaves a clear margin. */
      .stack = 4096 },
    { .name = "mkfs", .fn = cmd_mkfs,
      .help = "make a new, empty littlefs on the rootfs partition (root, unmounted)",
      .usage = "mkfs [-F] " ESPIX_FS_ROOT_PARTITION },
};

void espix_cmds_register_blk(void)
{
    espix_cmds_register_table(s_blk_cmds,
                              sizeof(s_blk_cmds) / sizeof(s_blk_cmds[0]));
}
