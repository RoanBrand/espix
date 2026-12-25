/*
 * Block devices: lsblk, blkid, mount, umount and mkfs.
 *
 * The first two describe the storage the USB host found: which device, how big,
 * which filesystems are on it, and, for the ones espix has no driver for, saying
 * so rather than staying silent.
 *
 * The other two mount and unmount those filesystems. Mounting goes through
 * espix's own VFS -- the volume is *not* registered at a prefix, because that
 * would route IDF directly to it with the permission check skipped (the reason
 * is in components/espix_fs/dev.c) -- and the filesystem itself is FAT, driven
 * out of espix_fs/fat.c. What this file owns is the part that needs to know
 * about both: which device and partition a name refers to, the block device view
 * over it, and the record that lets `umount` give that view back.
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

#include "espix_auth.h"
#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_shell.h"
#include "espix_usb.h"

#define TAG "blk"

#define LSBLK_USAGE  "usage: lsblk [disk]\n"
#define BLKID_USAGE  "usage: blkid [device]...\n"
#define MOUNT_USAGE \
    "usage: mount [-o uid=<id>[,gid=<id>][,ro|rw]] [device|/dev/device path]\n" \
    "       mount -o remount,ro|rw /\n"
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

/*
 * What is mounted where.
 *
 * espix_fs owns the mount table itself; this is the part only the command layer
 * can know -- which device a mount came from, and the block device *view* this
 * file created for a partition, which has to be given back when the mount goes.
 * A superfloppy has no view: it mounts the disk's own block device. Every mount
 * holds a reference on that, given back with the record.
 *
 * The records are not locked. Mounting is rare and the mount table underneath is
 * properly serialised, so the worst two concurrent mounts can do is both pick the
 * same free slot and leave one record behind — which shows as `umount` saying
 * `not mounted` for a mount that exists.
 */
typedef struct {
    bool                  used;
    char                  dev[ESPIX_USB_NAME_MAX];
    char                  path[ESPIX_PATH_MAX];
    /*
     * What lsblk called it, kept rather than re-derived: the type is decided once
     * when a volume is identified (see block_fstype() in espix_usb/host.c) and
     * asking the disk again from here would be a second read to arrive at the
     * same answer. `df` is what reads it.
     */
    char                  fstype[ESPIX_USB_FSTYPE_MAX];
    esp_blockdev_handle_t view;
    esp_blockdev_handle_t disk;     /* espix_usb's, with this mount's reference */
    /*
     * The session that mounted it. A non-root mount is allowed where the mount
     * point is already the caller's (see cmd_mount), and the volume then belongs
     * to them -- which is also what makes them the one who may unmount it, the
     * way Linux's `user` option does.
     */
    uint16_t              uid;
    /*
     * Mounted read-only. Carried on the *view* rather than here: this flag is
     * only for what `mount` prints, since the enforcement is the block device's
     * (see espix_fs_partition_view()). A mount record that said "ro" while the
     * volume below accepted writes would be worse than saying nothing.
     */
    bool                  readonly;
} mount_rec_t;

static mount_rec_t s_mounts[ESPIX_FS_MAX_MOUNTS];

static mount_rec_t *mount_by_path(const char *path)
{
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].path, path) == 0) {
            return &s_mounts[i];
        }
    }
    return NULL;
}

static mount_rec_t *mount_by_dev(const char *dev)
{
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].dev, dev) == 0) {
            return &s_mounts[i];
        }
    }
    return NULL;
}

static mount_rec_t *mount_free_slot(void)
{
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (!s_mounts[i].used) {
            return &s_mounts[i];
        }
    }
    return NULL;
}

/*
 * What `df` needs to know about a mount that espix_fs's own table does not hold.
 *
 * `df` walks espix_fs_mount_at(), which yields mount points and nothing else, so
 * these are how a row finds out where its volume came from and what it is.
 * Public within the component rather than reached for directly, because
 * s_mounts is this file's: an accessor keeps the one rule that matters -- a
 * record is only read while it is `used` -- in the file that maintains it.
 */
bool espix_blk_mount_source(const char *path, char *out, size_t out_len)
{
    const mount_rec_t *rec = mount_by_path(path);

    if (rec == NULL || out == NULL || out_len == 0) {
        return false;
    }

    /*
     * "/dev/sda2", which is what this volume is called everywhere else: dev.c
     * registers exactly that node for it, and `mount`/`umount` already accept
     * the spelling. GNU df prints the source in this column for the same
     * reason, so a value read off espix can be typed back into a command.
     */
    if (snprintf(out, out_len, "/dev/%s", rec->dev) >= (int)out_len) {
        return false;
    }
    return true;
}

bool espix_blk_mount_type(const char *path, char *out, size_t out_len)
{
    const mount_rec_t *rec = mount_by_path(path);

    if (rec == NULL || rec->fstype[0] == '\0' || out == NULL || out_len == 0) {
        return false;
    }
    return strlcpy(out, rec->fstype, out_len) < out_len;
}

/*
 * The disk a name refers to, and the partition within it when the name is a
 * partition's. `part` comes back NULL for a whole disk, which is the superfloppy
 * case: the filesystem is on the disk itself, not on a partition of it.
 */
static bool blk_lookup(const espix_usb_dev_t *devs, size_t n, const char *name,
                       const espix_usb_dev_t **disk,
                       const espix_usb_part_t **part)
{
    for (size_t i = 0; i < n; i++) {
        for (size_t j = 0; j < devs[i].nparts; j++) {
            if (strcmp(devs[i].parts[j].name, name) == 0) {
                *disk = &devs[i];
                *part = &devs[i].parts[j];
                return true;
            }
        }
        if (strcmp(devs[i].name, name) == 0) {
            *disk = &devs[i];
            *part = NULL;
            return true;
        }
    }
    return false;
}

/*
 * Whether espix has a driver for what lsblk named.
 *
 * One answer for both callers -- the command and the fstab applier -- so the
 * two cannot disagree about what may be mounted. `foreign` already means "not
 * one espix will ever open" and is decided where the type is named (see
 * block_fstype() in espix_usb/host.c), so what is left here is the one type
 * that is mountable only when it was built in.
 */
static bool mountable(bool foreign, const char *fstype)
{
    if (foreign || fstype[0] == '\0') {
        return false;
    }
    if (strcmp(fstype, "vfat") == 0) {
        return true;
    }
#if CONFIG_ESPIX_FS_EXFAT
    if (strcmp(fstype, "exfat") == 0) {
        return true;
    }
#endif
#if CONFIG_ESPIX_FS_EXT4
    return espix_usb_fstype_is_ext(fstype);
#else
    return false;       /* no driver for this type in this build */
#endif
}

/* `ro` is 1 or 0 when ro or rw was given, -1 when neither was. ext writes go
 * through lwext4's experimental extent code, so ext is read-only unless asked. */
static bool mount_readonly(int ro, const char *fstype)
{
    return (ro >= 0) ? (ro != 0) : espix_usb_fstype_is_ext(fstype);
}

/*
 * Who mounts a type, and who unmounts it.
 *
 * The pair to mountable() above: that one decides whether a type may be mounted
 * at all, these decide which driver does it, and all three read the same names
 * side by side so they cannot drift apart. Unmounting has to be told the type
 * rather than the path, because by then the path is a mounted volume and only
 * the record says which driver is under it.
 */
static esp_err_t mount_by_type(const char *fstype, const char *path,
                               esp_blockdev_handle_t dev,
                               uint16_t uid, uint16_t gid, bool readonly)
{
#if CONFIG_ESPIX_FS_EXT4
    if (espix_usb_fstype_is_ext(fstype)) {
        /* The flag goes to the driver, which mounts with it and refuses writes on
         * its own. FatFs is not told: its read-onlyness is the partition view the
         * caller built above, which is a stronger answer than a policy flag. */
        return espix_fs_mount_ext(path, dev, readonly, uid, gid);
    }
#endif
    (void)readonly;
    return espix_fs_mount_fat(path, dev, uid, gid);
}

/* A read-only ext mount replays first, through a writable view of its own. */
static esp_err_t replay_by_type(const char *fstype, const char *path,
                                esp_blockdev_handle_t disk, const espix_usb_part_t *part,
                                bool readonly)
{
#if CONFIG_ESPIX_FS_EXT4
    if (readonly && espix_usb_fstype_is_ext(fstype)) {
        esp_blockdev_handle_t dev = disk;
        if (part != NULL &&
            espix_fs_partition_view(disk, part->start, part->size, false, &dev) != ESP_OK) {
            return ESP_FAIL;
        }
        const esp_err_t err = espix_fs_ext_replay(path, dev);
        if (dev != disk) {
            dev->ops->release(dev);
        }
        return err;
    }
#endif
    (void)fstype; (void)path; (void)disk; (void)part; (void)readonly;
    return ESP_OK;
}

static esp_err_t unmount_by_type(const char *fstype, const char *path)
{
#if CONFIG_ESPIX_FS_EXT4
    if (espix_usb_fstype_is_ext(fstype)) {
        return espix_fs_unmount_ext(path);
    }
#endif
    return espix_fs_unmount_fat(path);
}

/*
 * `uid=<id>[,gid=<id>]`, the value `mount -o` takes.
 *
 * Numeric only. espix has no passwd lookup -- getpwnam is not implemented, and
 * the names a user would rather type live in /etc/passwd, which espix_auth reads
 * for itself -- so `id` prints the number to use. Names arrive with the fstab
 * parser, which has to resolve them anyway and can share cmd_fs.c's resolver.
 */
static bool parse_mount_opts(espix_session_t *s, const char *arg,
                             uint16_t *uid, uint16_t *gid, int *ro)
{
    char buf[64];

    if (strlcpy(buf, arg, sizeof(buf)) >= sizeof(buf)) {
        espix_eprintf(s, "mount: -o: too long\n");
        return false;
    }

    for (char *tok = strtok(buf, ","); tok != NULL; tok = strtok(NULL, ",")) {
        /*
         * `ro` and `rw` first, because they carry no value: a token that is one
         * of these must not fall through to the uid= parser and be reported as a
         * malformed id.
         */
        if (strcmp(tok, "ro") == 0) {
            *ro = 1;
            continue;
        }
        if (strcmp(tok, "rw") == 0) {
            *ro = 0;
            continue;
        }

        uint16_t   *out   = NULL;
        const char *value = NULL;

        if (strncmp(tok, "uid=", 4) == 0) {
            out   = uid;
            value = tok + 4;
        } else if (strncmp(tok, "gid=", 4) == 0) {
            out   = gid;
            value = tok + 4;
        } else {
            espix_eprintf(s, "mount: -o %s: only uid=, gid=, ro and rw are "
                             "understood\n", tok);
            return false;
        }

        char *end = NULL;
        const unsigned long n = strtoul(value, &end, 10);
        if (end == value || *end != '\0' || n > UINT16_MAX) {
            espix_eprintf(s, "mount: -o %s: not an id (a number, 0..65535)\n",
                          tok);
            return false;
        }
        *out = (uint16_t)n;
    }

    return true;
}

/*
 * mount: put a filesystem espix found on the port into the namespace.
 *
 * FAT and exFAT, and nothing else. The other names `lsblk` prints are there to
 * say what a volume *is* -- an attempt to mount one says "not supported" rather
 * than looking like a broken driver, which is the same reason the column exists.
 */
static int mount_over(espix_session_t *s, int argc, char **argv,
                      uint16_t owner_uid, uint16_t owner_gid, int ro,
                      espix_usb_dev_t *devs);

/* `mount -o remount,ro|rw /`: the rootfs, which needs no USB host. */
static int remount_root(espix_session_t *s, const char *opts, const char *path)
{
    if (strcmp(path, "/") != 0) {
        espix_eprintf(s, "mount: %s: only / can be remounted\n", path);
        return 1;
    }
    if (s == NULL || s->uid != 0) {
        espix_eprintf(s, "mount: only root can remount /\n");
        return 1;
    }
    bool ro;
    if (strcmp(opts, "remount,ro") == 0) {
        ro = true;
    } else if (strcmp(opts, "remount,rw") == 0) {
        ro = false;
    } else {
        espix_eprintf(s, "mount: -o %s: use remount,ro or remount,rw\n", opts);
        return 1;
    }

    const esp_err_t err = espix_fs_remount_root(ro);
    if (err == ESP_ERR_NOT_FOUND) {
        espix_eprintf(s, "mount: /: no rootfs is mounted (see dmesg)\n");
    } else if (err == ESP_ERR_INVALID_STATE) {
        espix_eprintf(s, "mount: /: busy: a file or directory is open on it\n");
    } else if (err != ESP_OK) {
        espix_eprintf(s, "mount: /: %s; running without a rootfs\n", strerror(errno));
    }
    return err == ESP_OK ? 0 : 1;
}

static int cmd_mount(espix_session_t *s, int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "-o") == 0 &&
        strncmp(argv[2], "remount", 7) == 0) {
        return remount_root(s, argv[2], argv[3]);
    }

    /* No operands: what is mounted, the root first. Readable by anyone, as
     * /proc/mounts is. */
    if (argc == 1) {
        const espix_fs_root_t root = espix_fs_root_state();
        if (root != ESPIX_FS_ROOT_ABSENT) {
            espix_printf(s, "%s on / type littlefs%s\n", ESPIX_FS_ROOT_PARTITION,
                         root == ESPIX_FS_ROOT_RO ? " (ro)" : "");
        }
    }

    if (!espix_usb_host_built()) {
        return argc == 1 ? 0 : no_host(s, "mount");
    }

    if (argc == 1) {
        for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
            if (s_mounts[i].used) {
                /*
                 * The type it was mounted as, with the two FAT spellings folded
                 * into one name. That fold predates ext and is deliberate: vfat
                 * and exFAT go through the same driver, and which of the two a
                 * volume is, is the volume's business rather than the mount's.
                 *
                 * Everything else prints what it is. There are three families
                 * now, so the hardcoded "fat" this used to print would name an
                 * ext volume wrongly -- which is the one thing a mount table must
                 * not do.
                 *
                 * `ro` appears only when it is set, as `mount(8)` prints things
                 * that are not the default.
                 */
                const bool fat = strcmp(s_mounts[i].fstype, "vfat") == 0 ||
                                 strcmp(s_mounts[i].fstype, "exfat") == 0;

                espix_printf(s, "%s on %s type %s%s\n", s_mounts[i].dev,
                             s_mounts[i].path,
                             fat ? "fat" : s_mounts[i].fstype,
                             s_mounts[i].readonly ? " (ro)" : "");
            }
        }
        return 0;
    }
    /*
     * `-o uid=<id>[,gid=<id>]`, anywhere among the arguments rather than only
     * first: GNU mount accepts it after the operands because getopt permutes,
     * and `mount sda1 /mnt -o uid=esp` is what fingers type. The first cut here
     * took it in position one only, which made the feature unusable in the
     * spelling anyone would reach for -- found by running exactly that.
     *
     * Root only: a session mounting at a directory of its own gets itself as the
     * owner with no option at all, and an option that could name someone else
     * would let a session hand away a volume it cannot then use.
     */
    uint16_t owner_uid = (s != NULL) ? s->uid : 0;
    uint16_t owner_gid = (s != NULL) ? s->gid : 0;
    int      ro        = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") != 0) {
            continue;
        }
        if (i + 1 >= argc) {
            espix_eprintf(s, MOUNT_USAGE);
            return 1;
        }
        if (s == NULL || s->uid != 0) {
            espix_eprintf(s, "mount: -o is root's to use\n");
            return 1;
        }
        if (!parse_mount_opts(s, argv[i + 1], &owner_uid, &owner_gid, &ro)) {
            return 1;
        }

        /* Drop the pair, keeping everything else in order. */
        for (int j = i; j + 2 <= argc; j++) {
            argv[j] = argv[j + 2];
        }
        argc -= 2;
        break;
    }

    if (argc != 3) {
        espix_eprintf(s, MOUNT_USAGE);
        return 1;
    }

    /*
     * The device table goes on the heap, as lsblk's does -- four espix_usb_dev_t
     * is about 3.5 KB -- and the body that uses it moves into mount_over() so
     * there is exactly one place to free it, rather than a free before each of
     * this command's many error returns.
     */
    espix_usb_dev_t *devs = heap_caps_malloc(sizeof(espix_usb_dev_t) * ESPIX_USB_MAX_DEVS,
                                             MALLOC_CAP_8BIT);
    if (devs == NULL) {
        espix_eprintf(s, "mount: no memory for the device table\n");
        return 1;
    }

    const int rc = mount_over(s, argc, argv, owner_uid, owner_gid, ro, devs);
    free(devs);
    return rc;
}

static int mount_over(espix_session_t *s, int argc, char **argv,
                      uint16_t owner_uid, uint16_t owner_gid, int ro,
                      espix_usb_dev_t *devs)
{
    char devbuf[ESPIX_USB_NAME_MAX];
    const char *devname = dev_operand(argv[1], devbuf, sizeof(devbuf));

    /* Resolved against the session's cwd like every other path argument, then
     * required to exist -- see below. */
    char abs[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[2], abs, sizeof(abs))) {
        return 1;
    }
    const char *path = abs;

    const size_t n = attached(s, "mount", devs);

    const espix_usb_dev_t  *disk = NULL;
    const espix_usb_part_t *part = NULL;

    if (!blk_lookup(devs, n, devname, &disk, &part)) {
        espix_eprintf(s, "mount: %s: no such device\n", devname);
        return 1;
    }

    const char *fstype  = (part != NULL) ? part->fstype : disk->fstype;
    const bool  foreign = (part != NULL) ? part->foreign : disk->foreign;

    if (fstype[0] == '\0') {
        espix_eprintf(s, "mount: %s: no filesystem espix can read\n", devname);
        return 1;
    }
    if (!mountable(foreign, fstype)) {
        espix_eprintf(s, "mount: %s: %s is not supported\n", devname, fstype);
        return 1;
    }
    const bool readonly = mount_readonly(ro, fstype);

    /*
     * The mount point has to be there already. Making it would be a directory
     * appearing out of nowhere, and hiding whatever stood there is the caller's
     * business rather than something to do silently.
     */
    struct stat st;
    if (stat(path, &st) != 0) {
        espix_eprintf(s, "mount: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        espix_eprintf(s, "mount: %s: not a directory\n", path);
        return 1;
    }

    /*
     * Root mounts anywhere; anyone else only where they already own the
     * directory. That is Linux's `user` option in effect -- the fstab entry which
     * grants it is, here, the mount point being theirs -- and it is what keeps a
     * session from mounting over a path it has no business claiming.
     *
     * Ownership comes from espix_fs_owner(), not from st.st_uid: espix does not
     * fill that field at all (nothing in the tree assigns it), because a stat is
     * what the filesystem below says and ownership is espix's own rule. sftp,
     * exec and the access checker all ask the same way, so this does too.
     *
     * The volume then belongs to them without anything else being done about it:
     * espix_fs_mount_fat() is handed the mounting session's uid and gid, and the
     * mode rule answers from that. So a stick `esp` mounts reads and writes as
     * `esp`, and a stick root mounts stays root's, which is what `sudo mount`
     * gets.
     */
    uint16_t dir_uid = 0;
    espix_fs_owner(path, NULL, &dir_uid, NULL);

    if (s == NULL || (s->uid != 0 && dir_uid != s->uid)) {
        espix_eprintf(s, "mount: %s: only its owner or root can mount here "
                         "(directory uid %u, session uid %u)\n",
                      path, (unsigned)dir_uid, (unsigned)(s ? s->uid : 0));
        return 1;
    }

    if (mount_by_path(path) != NULL) {
        espix_eprintf(s, "mount: %s: already mounted\n", path);
        return 1;
    }
    const mount_rec_t *other = mount_by_dev(devname);
    if (other != NULL) {
        /* Two FAT contexts over one disk would each cache the same sectors and
         * both write them back, so this is refused rather than allowed to be
         * confusing later. */
        espix_eprintf(s, "mount: %s: already mounted on %s\n", devname,
                      other->path);
        return 1;
    }

    mount_rec_t *rec = mount_free_slot();
    if (rec == NULL) {
        espix_eprintf(s, "mount: no free mount slot\n");
        return 1;
    }

    /*
     * The device is named by its *disk*, and a partition becomes a view over
     * that device using the offsets the partition table gave -- the same numbers
     * `lsblk` prints. Nothing is copied, and nothing is read until the
     * filesystem asks.
     *
     * espix's own view rather than IDF's esp_blockdev_generic_partition_get(),
     * which asserts where part.c returns an error.
     */
    esp_blockdev_handle_t disk_bdl = espix_usb_dev_blockdev(disk->name);
    if (disk_bdl == NULL) {
        espix_eprintf(s, "mount: %s: no block device (unplugged?)\n", disk->name);
        return 1;
    }

    esp_blockdev_handle_t view = NULL;
    esp_blockdev_handle_t dev  = disk_bdl;

    if (replay_by_type(fstype, path, disk_bdl, part, readonly) != ESP_OK) {
        espix_eprintf(s, "mount: %s: its journal cannot be replayed; dmesg says why\n",
                      devname);
        espix_usb_dev_blockdev_put(disk_bdl);
        return 1;
    }

    /*
     * A view whenever a partition needs slicing *or* the mount is read-only.
     *
     * The second half is the point: the disk handle is cached and shared by
     * espix_usb, so the read-only flag cannot go on it -- it would outlive this
     * mount and make the next one read-only too. A view over the whole disk
     * (start 0, and the disk's own size) is espix's own handle to mark, and it
     * is released with the mount like any partition's.
     */
    if (part != NULL || readonly) {
        const uint64_t start = (part != NULL) ? part->start : 0;
        const uint64_t size  = (part != NULL) ? part->size
                                              : disk_bdl->geometry.disk_size;
        const esp_err_t err = espix_fs_partition_view(disk_bdl, start, size,
                                                      readonly, &view);
        if (err != ESP_OK) {
            espix_eprintf(s, "mount: %s: cannot read the partition: %s\n",
                          devname, esp_err_to_name(err));
            espix_usb_dev_blockdev_put(disk_bdl);
            return 1;
        }
        dev = view;
    }

    const esp_err_t err = mount_by_type(fstype, path, dev, owner_uid, owner_gid,
                                        readonly);
    if (err != ESP_OK) {
        if (view != NULL) {
            view->ops->release(view);
        }
        espix_usb_dev_blockdev_put(disk_bdl);
        if (err == ESP_ERR_INVALID_STATE) {
            espix_eprintf(s, "mount: %s: already mounted\n", path);
        } else if (err == ESP_ERR_NOT_FOUND) {
            /* "not a FAT filesystem" is what a FAT mount used to say, and still
             * does; the ext driver names the type it looked for -- ext2, ext3 or
             * ext4, whichever the superblock's features said -- because that is
             * what lsblk reported and what the caller will recognise. */
            if (strcmp(fstype, "vfat") == 0 || strcmp(fstype, "exfat") == 0) {
                espix_eprintf(s, "mount: %s: not a FAT filesystem\n", devname);
            } else {
                espix_eprintf(s, "mount: %s: not an %s filesystem\n",
                              devname, fstype);
            }
        } else if (err == ESP_ERR_NO_MEM) {
            /* Two things answer with this one: FatFs has no free volume, or an
             * allocation failed. fat.c logs which, on this console, so this says
             * only what the command itself knows. */
            espix_eprintf(s, "mount: %s: cannot mount (no free volume, or out "
                             "of memory)\n", devname);
        } else {
            espix_eprintf(s, "mount: %s: %s\n", devname, esp_err_to_name(err));
        }
        return 1;
    }

    memset(rec, 0, sizeof(*rec));
    rec->used = true;
    rec->view = view;
    rec->disk = disk_bdl;
    rec->uid  = (s != NULL) ? s->uid : 0;
    rec->readonly = readonly;
    snprintf(rec->fstype, sizeof(rec->fstype), "%s", fstype);
    snprintf(rec->dev, sizeof(rec->dev), "%s", devname);
    snprintf(rec->path, sizeof(rec->path), "%s", path);

    /* Silent on success, like mount(8) without -v: a command that reports every
     * routine thing is one whose output nobody reads. */
    return 0;
}

/* One operand: a mount point, or a device name. Returns 0 when it went. */
static int umount_one(espix_session_t *s, const char *arg)
{
    /*
     * A path -- resolved like every other command's path argument -- or a device
     * name. umount(8) takes either and there is no reason to be stricter.
     */
    char abs[ESPIX_PATH_MAX];
    mount_rec_t *rec = NULL;

    if (espix_cmd_path(s, arg, abs, sizeof(abs))) {
        rec = mount_by_path(abs);
    }
    if (rec == NULL) {
        char devbuf[ESPIX_USB_NAME_MAX];
        rec = mount_by_dev(dev_operand(arg, devbuf, sizeof(devbuf)));
    }
    if (rec == NULL) {
        espix_eprintf(s, "umount: %s: not mounted\n", arg);
        return 1;
    }

    if (s == NULL || (s->uid != 0 && rec->uid != s->uid)) {
        espix_eprintf(s, "umount: %s: mounted by another user\n", rec->path);
        return 1;
    }

    const esp_err_t err = unmount_by_type(rec->fstype, rec->path);
    if (err == ESP_ERR_INVALID_STATE) {
        espix_eprintf(s, "umount: %s: busy -- a file is open on it\n", rec->path);
        return 1;
    }
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        espix_eprintf(s, "umount: %s: %s\n", rec->path, esp_err_to_name(err));
        return 1;
    }

    /* The view was this file's to create; the disk's reference goes back after it. */
    if (rec->view != NULL) {
        rec->view->ops->release(rec->view);
    }
    espix_usb_dev_blockdev_put(rec->disk);
    memset(rec, 0, sizeof(*rec));

    return 0;
}

/*
 * umount: take it back out, and give back what was made for it.
 *
 * Several operands, as umount(8) takes: `umount /mnt/a /mnt/b` is how a script
 * tidies up, and stopping at the first failure would leave the rest mounted with
 * nothing said about them. Every operand is attempted, and the exit status is 1
 * if any of them failed -- a single "not mounted" among three good ones is worth
 * knowing about rather than swallowing.
 *
 * Refused while anything is open on the mount, by the layer that can tell --
 * espix_fs answers ESP_ERR_INVALID_STATE rather than pulling a volume out from
 * under a reader who is halfway through a file.
 */
static int cmd_umount(espix_session_t *s, int argc, char **argv)
{
    if (!espix_usb_host_built()) {
        return no_host(s, "umount");
    }
    if (argc < 2) {
        espix_eprintf(s, UMOUNT_USAGE);
        return 1;
    }

    /* Root and the mounter; checked per operand, in umount_one(), because one
     * session can own one mount and not another. */
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (umount_one(s, argv[i]) != 0) {
            status = 1;
        }
    }
    return status;
}

/* ------------------------------------------------------------------ */

/*
 * The device a mount came from has gone.
 *
 * Called *before* the USB stack gives the block device back -- that order is the
 * whole point, and it is why this exists rather
 * than being left to an umount command: nothing else notices a stick leaving.
 *
 * Marked dead first, so anything still holding a file fails instead of reading
 * memory the USB stack is about to free, and then unmounted so the mount point is
 * free again. The unmount refuses while a file is open, and that refusal is fine:
 * the mount stays, marked, refusing everything until its reader is finished.
 */
static void device_gone(const char *dev)
{
    for (size_t i = 0; i < ESPIX_FS_MAX_MOUNTS; i++) {
        mount_rec_t *rec = &s_mounts[i];

        /*
         * Prefix, not equality: the hook names the *disk* -- "sda" -- while a
         * record holds whatever was mounted, which is usually a partition of it
         * ("sda1"). One letter plus digits means a disk name can never be a
         * prefix of another disk's, so this cannot match the wrong volume.
         */
        if (!rec->used || strncmp(rec->dev, dev, strlen(dev)) != 0) {
            continue;
        }

        char path[ESPIX_PATH_MAX];
        strlcpy(path, rec->path, sizeof(path));

        (void)espix_fs_mount_dead(path);

        /* Silent on purpose: no session is behind this, and the klog line the
         * mark writes is the record of it. */
        if (unmount_by_type(rec->fstype, path) == ESP_OK) {
            if (rec->view != NULL) {
                rec->view->ops->release(rec->view);
                rec->view = NULL;
            }
            espix_usb_dev_blockdev_put(rec->disk);
            memset(rec, 0, sizeof(*rec));
        }
    }
}

/* ------------------------------------------------------------------ */
/* /etc/fstab                                                          */
/* ------------------------------------------------------------------ */

#define FSTAB_PATH  "/etc/fstab"

/* The device column is wider than a name: "PARTUUID=" and eleven bytes of identity is 20. */
#define FSTAB_FIELD_MAX 24

/*
 * The file, when it has never been written. Everything in it is commented out:
 * uncommenting a line is the opt-in, and CONFIG_FATFS_VOLUME_COUNT is 2, so a
 * policy enabled by default would be a default failure.
 */
/* The owner an entry that names none gets. A stick that is served over NFS is
 * not root's, and nobody is logged in to be asked, so this is the account to
 * fall back to -- the same one the template's examples name. */
#define FSTAB_DEFAULT_OWNER "esp"

static const char FSTAB_TEMPLATE[] =
    "# espix fstab -- not Linux's.\n"
    "#\n"
    "#   <device>       <mount point>   [owner]   [options]\n"
    "#\n"
    "# device       sda1, sd*1, or an identity blkid prints: LABEL=, UUID=, PARTUUID=\n"
    "# mount point  %s becomes the device name\n"
    "# owner        an account name, a uid, or - for root; " FSTAB_DEFAULT_OWNER " if left out\n"
    "# options      comma-separated, as Linux writes them: noauto, ro, rw, uid=, gid=;\n"
    "#              an ext volume is read-only unless rw is given\n"
    "#\n"
    "# An identity must match exactly one volume.\n"
    "#\n"
    "#   sd*1   /media/%s   esp\n"
    "#   sda4   /srv/backup -        noauto\n"
    "#   sda2   /media/%s   -        ro\n";

/* `*` matches any run of characters, and that is the whole pattern language:
 * enough for "partition N of any disk", and small enough to check by reading. */
static bool fstab_glob(const char *pat, const char *name)
{
    while (*pat != '\0') {
        if (*pat == '*') {
            pat++;
            if (*pat == '\0') {
                return true;
            }
            for (const char *p = name; *p != '\0'; p++) {
                if (fstab_glob(pat, p)) {
                    return true;
                }
            }
            return false;
        }
        if (*name == '\0' || *pat != *name) {
            return false;
        }
        pat++;
        name++;
    }
    return *name == '\0';
}

/* What the device column holds: a name, a wildcard, or a blkid identity. See docs/USB-HOST.md. */
typedef enum {
    FSTAB_IDENT_NONE,
    FSTAB_IDENT_LABEL,
    FSTAB_IDENT_UUID,
    FSTAB_IDENT_PARTUUID,
} fstab_ident_t;

static fstab_ident_t fstab_ident_kind(const char *field)
{
    if (strncmp(field, "LABEL=", 6) == 0) {
        return FSTAB_IDENT_LABEL;
    }
    if (strncmp(field, "UUID=", 5) == 0) {
        return FSTAB_IDENT_UUID;
    }
    if (strncmp(field, "PARTUUID=", 9) == 0) {
        return FSTAB_IDENT_PARTUUID;
    }
    return FSTAB_IDENT_NONE;
}

/* Whether this volume answers to the device column. Case is not significant. */
static bool fstab_match(const char *field, const espix_usb_dev_t *disk,
                        const espix_usb_part_t *part)
{
    const char *name  = (part != NULL) ? part->name : disk->name;
    const char *label = (part != NULL) ? part->label : disk->label;
    const char *uuid  = (part != NULL) ? part->uuid : disk->uuid;
    const char *puuid = (part != NULL) ? part->partuuid : "";

    switch (fstab_ident_kind(field)) {
    case FSTAB_IDENT_LABEL:
        return label[0] != 0 && strcasecmp(field + 6, label) == 0;
    case FSTAB_IDENT_UUID:
        return uuid[0] != 0 && strcasecmp(field + 5, uuid) == 0;
    case FSTAB_IDENT_PARTUUID:
        return puuid[0] != 0 && strcasecmp(field + 9, puuid) == 0;
    case FSTAB_IDENT_NONE:
    default:
        return fstab_glob(field, name);
    }
}

/* A decimal 16-bit number and nothing else: an id, not a prefix of one. */
static bool fstab_u16(const char *s, uint16_t *out)
{
    char *end = NULL;
    const unsigned long n = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || n > UINT16_MAX) {
        return false;
    }
    *out = (uint16_t)n;
    return true;
}

/* `uid`/`gid` from an owner field: an account name, a number, or `-` for root. */
static bool fstab_owner(const char *word, uint16_t *uid, uint16_t *gid)
{
    if (strcmp(word, "-") == 0) {
        *uid = 0;
        *gid = 0;
        return true;
    }

    if (fstab_u16(word, uid)) {
        *gid = *uid;
        return true;
    }

    espix_user_t u;
    if (espix_auth_lookup(word, &u) != ESP_OK) {
        return false;
    }
    *uid = u.uid;
    *gid = u.gid;
    return true;
}

/* The mount point, with `%s` replaced by the device name when it has one. A
 * point without `%s` is used as written, which is how a policy names one
 * particular stick. Replaced by hand rather than through printf: a format string
 * read out of a file is a class of bug worth not having, root's file or not. */
static void fstab_path(char *out, size_t len, const char *tmpl, const char *name)
{
    const char *at = strstr(tmpl, "%s");

    if (at == NULL) {
        strlcpy(out, tmpl, len);
        return;
    }

    const size_t head = (size_t)(at - tmpl);
    const size_t mid  = strlen(name);
    const size_t tail = strlen(at + 2);

    if (head + mid + tail + 1 > len) {
        out[0] = '\0';
        return;
    }

    memcpy(out, tmpl, head);
    memcpy(out + head, name, mid);
    memcpy(out + head + mid, at + 2, tail + 1);
}

/* Make every component of a templated mount point that is missing; a literal point is left alone. */
static bool fstab_mkdirs(const char *path)
{
    char buf[ESPIX_PATH_MAX];

    if (path[0] != '/' || strlen(path) >= sizeof(buf)) {
        return false;
    }
    strlcpy(buf, path, sizeof(buf));

    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
            return false;
        }
        *p = '/';
    }

    return mkdir(buf, 0755) == 0 || errno == EEXIST;
}

/*
 * Mount one volume where fstab says, as the owner it names.
 *
 * Quiet about failure: this runs with nobody watching, and a log line is the
 * only thing anybody can do about it at that moment.
 */
static void fstab_mount(const espix_usb_dev_t *disk,
                        const espix_usb_part_t *part,
                        const char *path, uint16_t uid, uint16_t gid, int ro,
                        bool templated)
{
    const char *fstype  = (part != NULL) ? part->fstype : disk->fstype;
    const bool  foreign = (part != NULL) ? part->foreign : disk->foreign;

    if (!mountable(foreign, fstype)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: %s is not one to mount", path,
                   fstype[0] != '\0' ? fstype : "unrecognised");
        return;
    }
    const bool readonly = mount_readonly(ro, fstype);

    struct stat st;
    const bool absent = (stat(path, &st) != 0);

    if (absent && templated && fstab_mkdirs(path)) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: created the mount point", path);
    } else if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "%s: no such directory; not mounting there", path);
        return;
    }
    if (mount_by_path(path) != NULL) {
        return;                     /* already mounted; nothing to add */
    }

    esp_blockdev_handle_t disk_bdl = espix_usb_dev_blockdev(disk->name);
    if (disk_bdl == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no block device", disk->name);
        return;
    }

    esp_blockdev_handle_t view = NULL;
    esp_blockdev_handle_t dev  = disk_bdl;

    if (replay_by_type(fstype, path, disk_bdl, part, readonly) != ESP_OK) {
        espix_usb_dev_blockdev_put(disk_bdl);
        return;
    }

    /* The same rule as cmd_mount: a view for a partition, and for a read-only
     * mount on a whole disk, so the flag lands on a handle espix owns. */
    if (part != NULL || readonly) {
        const uint64_t start = (part != NULL) ? part->start : 0;
        const uint64_t size  = (part != NULL) ? part->size
                                              : disk_bdl->geometry.disk_size;
        if (espix_fs_partition_view(disk_bdl, start, size, readonly, &view) != ESP_OK) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: cannot read the partition",
                       path);
            espix_usb_dev_blockdev_put(disk_bdl);
            return;
        }
        dev = view;
    }

    const esp_err_t err = mount_by_type(fstype, path, dev, uid, gid, readonly);
    if (err != ESP_OK) {
        if (view != NULL) {
            view->ops->release(view);
        }
        espix_usb_dev_blockdev_put(disk_bdl);
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: cannot mount: %s", path,
                   esp_err_to_name(err));
        return;
    }

    mount_rec_t *rec = mount_free_slot();
    if (rec == NULL) {
        if (unmount_by_type(fstype, path) == ESP_OK) {
            if (view != NULL) {
                view->ops->release(view);
            }
            espix_usb_dev_blockdev_put(disk_bdl);
        }
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no free mount slot", path);
        return;
    }

    memset(rec, 0, sizeof(*rec));
    rec->used = true;
    rec->view = view;
    rec->disk = disk_bdl;
    snprintf(rec->dev, sizeof(rec->dev), "%s",
             (part != NULL) ? part->name : disk->name);
    snprintf(rec->path, sizeof(rec->path), "%s", path);
    snprintf(rec->fstype, sizeof(rec->fstype), "%s", fstype);
    rec->readonly = readonly;
    /*
     * `uid` is the *owner*, not a mounter, because there is no session here --
     * and that is also who may unmount it, which is what an fstab `user` entry
     * means on Linux.
     */
    rec->uid = uid;

    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: mounted %s at %s", FSTAB_PATH,
               rec->dev, path);
}

/* One matched volume: a partition, or the disk itself when it has no table. */
typedef struct {
    size_t disk;
    size_t part;
    bool   is_part;
} fstab_hit_t;

/* Every line that matches this device, or the template if the file is absent. */
static void fstab_apply(const espix_usb_dev_t *devs, size_t n, const char *dev)
{
    FILE *f = fopen(FSTAB_PATH, "r");
    if (f == NULL) {
        FILE *t = fopen(FSTAB_PATH, "w");
        if (t != NULL) {
            fputs(FSTAB_TEMPLATE, t);
            fclose(t);
            espix_klog(ESPIX_KLOG_INFO, TAG,
                       "%s: written, with the examples commented out",
                       FSTAB_PATH);
        }
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f) != NULL) {
        char *hash = strchr(line, '#');
        if (hash != NULL) {
            *hash = '\0';
        }

        char field[FSTAB_FIELD_MAX];
        char point[ESPIX_PATH_MAX];
        char owner[ESPIX_USER_MAX] = FSTAB_DEFAULT_OWNER;
        char opts[64] = "";

        /* The widths are the buffers' sizes minus one, and no more: an account
         * name is 16 bytes in espix, which is exactly what a 17-byte buffer
         * holds, and a wider conversion would write past it. Two fields are
         * enough -- the owner stays the default one -- because an entry that
         * says nothing about ownership should not mount as root. */
        const int nf = sscanf(line, "%23s %127s %16s %63s", field, point,
                              owner, opts);
        if (nf < 2) {
            continue;
        }

        uint16_t uid = 0;
        uint16_t gid = 0;
        if (!fstab_owner(owner, &uid, &gid)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no such account: %s",
                       FSTAB_PATH, owner);
            continue;
        }

        /* The options are Linux's list: comma-separated, each bare or
         * name=value, and one we do not know is skipped rather than refused --
         * nothing in it is needed to mount. uid=/gid= name the owner the way the
         * owner column does and win over it, because a Linux-minded line will
         * have written them there. */
        int  ro = -1;
        bool noauto = false;

        for (char *o = opts; *o != '\0'; ) {
            char *comma = strchr(o, ',');
            if (comma != NULL) {
                *comma = '\0';
            }

            if (strcmp(o, "noauto") == 0) {
                noauto = true;
            } else if (strcmp(o, "ro") == 0) {
                /* Passed down to the mount, not acted on here: the enforcement
                 * is the block device's, and this only decides what the mount is
                 * made read-only as. */
                ro = 1;
            } else if (strcmp(o, "rw") == 0) {
                ro = 0;
            } else if (strncmp(o, "uid=", 4) == 0) {
                (void)fstab_u16(o + 4, &uid);
            } else if (strncmp(o, "gid=", 4) == 0) {
                (void)fstab_u16(o + 4, &gid);
            }

            o = (comma != NULL) ? comma + 1 : o + strlen(o);
        }

        if (noauto) {
            continue;
        }

        /* Matches are collected first: an identity matching several volumes mounts none and logs why. */
        fstab_hit_t hits[ESPIX_USB_MAX_DEVS * (1 + ESPIX_USB_MAX_PARTS)];
        size_t nhits = 0;
        const bool identity = (fstab_ident_kind(field) != FSTAB_IDENT_NONE);

        for (size_t i = 0; i < n && nhits < sizeof(hits) / sizeof(hits[0]); i++) {
            if (strcmp(devs[i].name, dev) != 0) {
                continue;           /* a different disk */
            }

            /* The disk itself first -- a superfloppy has no partitions -- and
             * then each partition. */
            if (fstab_match(field, &devs[i], NULL)) {
                hits[nhits].disk = i;
                hits[nhits].is_part = false;
                nhits++;
            }

            for (size_t j = 0; j < devs[i].nparts; j++) {
                if (!fstab_match(field, &devs[i], &devs[i].parts[j])) {
                    continue;
                }
                hits[nhits].disk = i;
                hits[nhits].part = j;
                hits[nhits].is_part = true;
                nhits++;
            }
        }

        if (identity && nhits > 1) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "%s: %s matches %u volumes; mounting none",
                       FSTAB_PATH, field, (unsigned)nhits);
            continue;
        }

        for (size_t h = 0; h < nhits; h++) {
            const espix_usb_dev_t *d = &devs[hits[h].disk];
            const espix_usb_part_t *p = hits[h].is_part ? &d->parts[hits[h].part]
                                                       : NULL;
            char path[ESPIX_PATH_MAX];

            fstab_path(path, sizeof(path), point, p != NULL ? p->name : d->name);
            if (path[0] != 0) {
                fstab_mount(d, p, path, uid, gid, ro,
                            strstr(point, "%s") != NULL);
            }
        }
    }

    fclose(f);
}

/* A storage device has appeared: apply /etc/fstab. Runs on the USB work task. */
static void device_added(const char *dev)
{
    /*
     * Static, not automatic: this array is a couple of KB and this function runs
     * on the USB work task, whose stack cannot hold it -- it overflowed when this
     * was a local. Attaches are serialised by the host's attach lock, so one
     * buffer is enough.
     */
    static espix_usb_dev_t devs[ESPIX_USB_MAX_DEVS];

    const size_t n = espix_usb_devlist(devs, ESPIX_USB_MAX_DEVS);

    fstab_apply(devs, n, dev);
}

/* A disk and each of its partitions are in /dev while it is attached, and /etc/fstab is applied to them. */
static void usb_disk(const espix_usb_dev_t *disk, bool attached)
{
    if (!attached) {
        device_gone(disk->name);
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
        device_added(disk->name);
    }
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
      .help = "mount a FAT filesystem (root, or the mount point's owner)",
      .usage = "mount [-o uid=<id>[,gid=<id>]] [device|/dev/device path] | "
               "mount -o remount,ro|rw /",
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
    espix_usb_set_dev_hook(usb_disk);
}
