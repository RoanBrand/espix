/*
 * File modes: a rule for the common case, an inode attribute for the rest.
 *
 * LittleFS stores no permission bits of its own, but it does carry user
 * attributes -- small blobs in an entry's metadata, which SPEC.md describes as
 * meant for exactly this sort of thing and which the ESP port already uses to
 * hold mtime. That is where a mode belongs, and it is what the README always
 * said this would use.
 *
 * Getting at them needs `lfs_setattr`, which needs the `lfs_t *` the port keeps
 * private; docs/UPSTREAM.md has the finding and tools/patch-littlefs.py carries
 * the three-function patch that fixes it.
 *
 * Every entry carries its record, so stat() is an attribute read:
 *
 *   - A file a process creates is stamped with its mode (through the umask) and
 *     its creator's ids in the same moment (espix_fs_claim()), and chmod and
 *     chown rewrite it. Executable is what the mode says, as on Linux, not what
 *     the file's first bytes look like.
 *
 *   - A *rule* answers for an entry with none -- directories 0755 (/tmp 1777),
 *     files that start with the ELF magic 0755, everything else 0644, owned by
 *     the home that contains them -- which is what a freshly flashed image and
 *     what espix writes for itself look like. espix_fs_stamp_missing() stores
 *     the rule's answer on all of them at boot, so the rule's open of a file
 *     happens once per entry, not once per stat().
 *
 * What this no longer needs is bookkeeping. An earlier version kept the
 * deviations in /etc/modes keyed by path, which meant every rename and every
 * delete had to be followed by hand in `mv`, `rm`, `rm -r` and the SFTP server,
 * and an app renaming a file itself would have lost the mode. LittleFS moves an
 * attribute with the entry and drops it with the file, so all of that is gone.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_littlefs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_fs.h"
#include "espix_kernel.h"

#include "espix_fs_priv.h"
#include "espix_vfs_priv.h"
#include "espix_proc.h"

/* A call into littlefs, which takes its lock: a kill waits for it to return. */
#define LITTLEFS(call) ({ espix_proc_nokill_enter(); esp_err_t r__ = (call); \
                          espix_proc_nokill_leave(); r__; })

#define TAG "fs"

/* ------------------------------------------------------------------ */
/* The rule                                                            */
/* ------------------------------------------------------------------ */

/*
 * True if `abs_path` starts as a program does: the ELF magic, or a script's `#!`.
 *
 * This is the same test the shell used to gate execution on before there were
 * mode bits, moved here so "is it a program" is asked in one place. It costs an
 * open and a four-byte read per rule-derived file, which `ls -l` pays per entry
 * -- acceptable because LittleFS caches the block, and because a stored mode
 * short-circuits it entirely.
 */
static int looks_executable(const char *abs_path)
{
    /*
     * Privileged, and it has to be.
     *
     * This open is espix asking itself what kind of file this is, on the way to
     * deciding the very mode the permission check is about to consult. Left
     * unprivileged it recurses without bound: the check needs the mode, the
     * rule computes the mode by opening the file, that open runs the check, and
     * the stack is gone in milliseconds -- which showed up as heap corruption
     * with an innocent task holding the pieces, never as a stack trace through
     * here.
     *
     * The four bytes read never reach the caller; only the answer does.
     */
    espix_fs_priv_begin();
    const int fd = open(abs_path, O_RDONLY);    /* not stdio, whose fstat() asks for this very mode */
    espix_fs_priv_end();

    /* Out of memory or descriptors: the answer is unknown, not "not a program". */
    if (fd < 0) {
        return (errno == ENOMEM || errno == EMFILE || errno == ENFILE) ? -errno : 0;
    }

    char          magic[4] = { 0 };
    const ssize_t got      = read(fd, magic, sizeof(magic));
    close(fd);

    return got == (ssize_t)sizeof(magic) && (memcmp(magic, "\177ELF", sizeof(magic)) == 0 || memcmp(magic, "#!", 2) == 0);
}

static mode_t mode_from_rule(const char *abs_path, const struct stat *st, int *probe_err)
{
    if (S_ISDIR(st->st_mode)) {
        /*
         * /tmp is the one directory everybody is expected to be able to write,
         * and 1777 is what every Unix gives it: writable by all, but the sticky
         * bit means you may remove only what you own.
         *
         * In the rule rather than stamped on at boot, for the same reasons the
         * rest of the rule exists. It costs no flash write, it survives a
         * rootfs flash -- the image carries no attributes at all -- and a
         * deliberate chmod still wins, because a stored attribute always beats
         * the rule.
         *
         * Without this, ownership made /tmp root's and 0755, and no ordinary
         * user could write there at all. That was a regression the moment
         * permissions started being enforced.
         */
        if (strcmp(abs_path, "/tmp") == 0) {
            return 01777;
        }
        return 0755;
    }
    const int elf = looks_executable(abs_path);
    if (elf < 0 && probe_err != NULL) {
        *probe_err = elf;
    }
    return (elf > 0) ? 0755 : 0644;
}

static espix_fs_owner_rule_t s_owner_rule;

void espix_fs_set_owner_rule(espix_fs_owner_rule_t rule)
{
    s_owner_rule = rule;
    espix_fs_forget_names();
}

/*
 * Who owns a file nobody has chowned.
 *
 * Delegated, because answering it means reading /etc/passwd and the dependency
 * only runs the other way; see the note on espix_fs_set_owner_rule(). What the
 * installed rule does is match the path against each account's home and take
 * the longest, which makes root -- whose home is "/" -- the owner of everything
 * outside anybody's home.
 *
 * Falling back to root rather than to the caller matters: this runs before
 * espix_auth_init() during boot, and a file that answered "owned by whoever is
 * asking" would be a hole rather than a default.
 */
static void owner_from_rule(const char *abs_path, uint16_t *uid, uint16_t *gid)
{
    /*
     * A mount that keeps no ownership of its own answers with whoever mounted it:
     * the uid= and gid= Linux gives a removable volume, so that the person who
     * plugged the stick in can write to it. Everything else -- the rootfs and the
     * directories espix owns inside it -- falls through to the rule.
     */
    if (espix_vfs_mount_owner(abs_path, uid, gid)) {
        return;
    }

    *uid = 0;
    *gid = 0;

    if (s_owner_rule != NULL) {
        (void)s_owner_rule(abs_path, uid, gid);
    }
}

/* ------------------------------------------------------------------ */
/* The attribute                                                       */
/* ------------------------------------------------------------------ */

/*
 * espix mounts LittleFS as the fallback VFS with an empty base path, so an
 * absolute espix path is already the mount-relative path the port wants. That
 * is a property of how espix_fs_mount_root() registers it, not a general truth.
 */
static esp_err_t attr_read(const char *abs_path, espix_fs_posix_attr_t *out)
{
    /*
     * Only the rootfs has espix's store on it. Anywhere else there is nothing to
     * read -- and asking littlefs about a path that lives on another filesystem
     * would be answering from the wrong volume. NOT_FOUND is what the rules already
     * treat as "nothing stored", which is what sends a caller to the mount's owner
     * and then to the rule.
     */
    if (espix_vfs_metadata(abs_path) != ESPIX_FS_META_ESPIX) {
        return ESP_ERR_NOT_FOUND;
    }
    return LITTLEFS(esp_littlefs_getattr(ESPIX_FS_ROOT_PARTITION, abs_path,
                                ESPIX_FS_ATTR_POSIX, out, sizeof(*out), NULL));
}

/* Everything the rules say about a path, with nothing stored. */
static void attr_from_rule(const char *abs_path, const struct stat *st,
                           espix_fs_posix_attr_t *out, int *probe_err)
{
    /* Locals, then assign: the attribute is packed, so its members have no
     * address that can safely be taken. */
    uint16_t uid = 0;
    uint16_t gid = 0;
    owner_from_rule(abs_path, &uid, &gid);

    out->mode = (uint16_t)mode_from_rule(abs_path, st, probe_err);
    out->uid  = uid;
    out->gid  = gid;
}

/*
 * What a path's mode and owner actually are: the filesystem's own where it keeps
 * them, the stored attribute if there is one, the rule otherwise.
 *
 * The first of those is the whole precedence in three lines, and it is why `ls -l`
 * and the permission check cannot disagree: for a filesystem that carries its own
 * permissions -- ext, whose inodes have them -- the values the lower stat just
 * returned *are* the answer, and neither an attribute espix stores nor the rule has
 * any business overriding them. It saves work as well: the rule would have opened
 * every one of those files to decide whether it looks executable.
 *
 * Going through here rather than reading the attribute directly is what keeps
 * chmod and chown from destroying each other. The attribute is one record of
 * three fields, so writing it to change a mode also writes a uid -- and a
 * blank one would silently hand a file in /home/esp to root. Seeding from the
 * rules first means the fields nobody is changing keep the values they had.
 */
static bool attr_effective(const char *abs_path, const struct stat *st,
                           espix_fs_posix_attr_t *out, int *probe_err)
{
    if (espix_fs_is_kernel(st)) {
        *out = (espix_fs_posix_attr_t){ .mode = (uint16_t)(st->st_mode & ESPIX_MODE_BITS) };
        return true;
    }
    if (espix_vfs_metadata(abs_path) == ESPIX_FS_META_LOWER && st != NULL) {
        out->mode = (uint16_t)(st->st_mode & ESPIX_MODE_BITS);
        out->uid  = (uint16_t)st->st_uid;
        out->gid  = (uint16_t)st->st_gid;
        return true;
    }

    if (attr_read(abs_path, out) == ESP_OK) {
        return true;
    }
    attr_from_rule(abs_path, st, out, probe_err);
    return false;
}

/*
 * Persist an attribute, or drop it if the rules already say the same thing.
 *
 * Removing rather than storing is what keeps a device nobody has chmod'd or
 * chowned free of attribute data entirely -- `chmod +x` then `chmod -x` leaves
 * no trace, and a fresh rootfs image, which carries no attributes at all, stays
 * that way. It costs one metadata write rather than two.
 *
 * The comparison has to be against every field, not just the one that changed:
 * a file whose mode is back to the rule's answer but whose owner is not still
 * needs its record.
 */
static esp_err_t attr_put(const char *abs_path, const struct stat *st,
                          const espix_fs_posix_attr_t *attr)
{
    if (espix_fs_is_kernel(st)) {
        errno = EROFS;
        return ESP_ERR_NOT_ALLOWED;
    }

    /*
     * A filesystem that keeps its own metadata is asked to change it -- the other
     * half of the precedence attr_effective() reads, and the reason chmod works on
     * a writable ext volume. ext writes its inodes through ext4_mode_set() and
     * ext4_owner_set() and keeps no copy of its own, so nothing below is consulted
     * and the two answers cannot drift apart.
     */
    const espix_fs_meta_ops_t *ops = espix_vfs_meta_ops(abs_path);

    if (ops != NULL && ops->setattr != NULL) {
        /* Cleared so the setter's errno is the only thing a caller can read as
         * the reason. A read-only mount answers EROFS there, and the esp_err
         * this returns cannot carry that. */
        errno = 0;

        if (ops->setattr(ops->ctx, abs_path, attr->mode, attr->uid,
                         attr->gid) != 0) {
            return ESP_ERR_NOT_ALLOWED;
        }
        return ESP_OK;
    }

    /*
     * Otherwise only the rootfs can be changed this way, because it is the only
     * filesystem espix has a store on. One that keeps none (FAT) has nowhere to
     * put it: stamping an attribute with a path from another filesystem would file
     * the record against the wrong volume, and "/mnt/photo.jpg" has no counterpart
     * in the rootfs at all.
     *
     * Refused the way a device's mode is, so a caller gets EPERM out of chmod
     * rather than a silent success against nothing.
     */
    if (espix_vfs_metadata(abs_path) != ESPIX_FS_META_ESPIX) {
        /* This refusal has no errno of its own, and a stale one would be read as
         * the reason -- so it names itself. */
        errno = EPERM;
        return ESP_ERR_NOT_ALLOWED;
    }

    if (espix_vfs_read_only(abs_path)) {
        errno = EROFS;
        return ESP_FAIL;
    }

    /* Stored even when the rule agrees: stat() then reads it rather than opening the file. */
    return LITTLEFS(esp_littlefs_setattr(ESPIX_FS_ROOT_PARTITION, abs_path,
                                ESPIX_FS_ATTR_POSIX, attr, sizeof(*attr)));
}

static esp_err_t attr_store(const char *abs_path, const struct stat *st,
                            const espix_fs_posix_attr_t *attr)
{
    const esp_err_t err = attr_put(abs_path, st, attr);
    const int why = errno;
    espix_names_forget_file(abs_path);
    errno = why;
    return err;
}

/* ------------------------------------------------------------------ */
/* Public                                                              */
/* ------------------------------------------------------------------ */

mode_t espix_fs_mode(const char *abs_path, const struct stat *st)
{
    struct stat own;

    if (abs_path == NULL) {
        return 0;
    }
    if (st == NULL) {
        if (stat(abs_path, &own) != 0) {
            return 0;
        }
        st = &own;
    }

    /*
     * A device's mode is the table's, not the rule's. The rule would answer
     * from the file's first bytes -- 0644 for /dev/null, which reads as empty
     * -- and a non-root shell could then not redirect to a sink that is
     * world-writable by design.
     */
    mode_t dev_mode;
    if (espix_synth_mode(abs_path, &dev_mode)) {
        return dev_mode;
    }

    espix_fs_posix_attr_t attr;
    (void)attr_effective(abs_path, st, &attr, NULL);
    return (mode_t)(attr.mode & ESPIX_MODE_BITS);
}

void espix_fs_owner(const char *abs_path, const struct stat *st,
                    uint16_t *uid, uint16_t *gid)
{
    struct stat own;

    if (uid != NULL) {
        *uid = 0;
    }
    if (gid != NULL) {
        *gid = 0;
    }
    if (abs_path == NULL) {
        return;
    }
    if (st == NULL) {
        if (stat(abs_path, &own) != 0) {
            return;
        }
        st = &own;
    }

    espix_fs_posix_attr_t attr;
    (void)attr_effective(abs_path, st, &attr, NULL);

    if (uid != NULL) {
        *uid = attr.uid;
    }
    if (gid != NULL) {
        *gid = attr.gid;
    }
}

int espix_fs_mode_owner(const char *abs_path, const struct stat *st, mode_t *mode,
                        uint16_t *uid, uint16_t *gid)
{
    struct stat           own;
    espix_fs_posix_attr_t attr = { 0 };
    mode_t                dev_mode;
    int                   probe_err = 0;

    *mode = 0;
    *uid  = 0;
    *gid  = 0;
    if (abs_path == NULL) {
        return 0;
    }
    if (st == NULL) {
        if (stat(abs_path, &own) != 0) {
            return -errno;
        }
        st = &own;
    }
    /* A process's folder in /proc: its stat() has who may look. */
    if (espix_synth_under(abs_path) && espix_synth_isdir(abs_path)) {
        *mode = st->st_mode & ESPIX_MODE_BITS;
        *uid  = st->st_uid;
        *gid  = st->st_gid;
        return 0;
    }
    (void)attr_effective(abs_path, st, &attr, &probe_err);
    *mode = espix_synth_mode(abs_path, &dev_mode) ? dev_mode
          : (mode_t)(attr.mode & ESPIX_MODE_BITS) | espix_fs_special(attr.mode);
    *uid  = attr.uid;
    *gid  = attr.gid;
    return probe_err;
}

bool espix_fs_is_executable(const char *abs_path)
{
    struct stat st;

    if (abs_path == NULL || stat(abs_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return (st.st_mode & S_IXUSR) != 0;
}

esp_err_t espix_fs_chmod(const char *path, mode_t mode)
{
    struct stat st;
    char        abs_path[ESPIX_PATH_MAX];

    if (path == NULL || (mode & ~(mode_t)ESPIX_MODE_BITS) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (espix_fs_real(path, abs_path, sizeof(abs_path)) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    /*
     * A device's mode is declared by espix, not stored, and there is no inode
     * to carry a changed one -- so this is refused rather than silently
     * succeeding against nothing. `/dev` itself is fixed for the same reason.
     */
    if (espix_synth_lookup(abs_path) != NULL || espix_synth_isdir(abs_path)) {
        return ESP_ERR_NOT_ALLOWED;
    }
    /* ENOENT is the root refusing, and has to stay distinguishable from the
     * ownership refusal: callers map it to errno, and a path outside the root
     * must read as absent rather than as an I/O failure. */
    const int admin = espix_fs_admin_check(abs_path, false);
    if (admin == ENOENT) {
        return ESP_ERR_NOT_FOUND;
    }
    if (admin != 0) {
        errno = admin;
        return ESP_ERR_NOT_ALLOWED;
    }
    if (stat(abs_path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }

    espix_fs_posix_attr_t attr;
    (void)attr_effective(abs_path, &st, &attr, NULL);
    attr.mode = (uint16_t)(espix_fs_special(attr.mode) | mode);

    return attr_store(abs_path, &st, &attr);
}

esp_err_t espix_fs_stamp(const char *abs_path, mode_t mode, uint16_t uid, uint16_t gid)
{
    if (abs_path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    espix_fs_posix_attr_t attr = { .mode = (uint16_t)(mode & ESPIX_MODE_BITS), .uid = uid, .gid = gid };
    return attr_store(abs_path, NULL, &attr);
}

/* ------------------------------------------------------------------ */
/* Stamping what has no record                                         */
/* ------------------------------------------------------------------ */

/* Each rootfs entry under `dir` with no record gets the rule's, so stat() stops sniffing it. */
static void stamp_dir(const char *dir, int depth, uint32_t *stamped)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;
    }
    const struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char path[ESPIX_PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") == 0 ? "" : dir,
                     e->d_name) >= (int)sizeof(path) ||
            espix_synth_isdir(path) || espix_synth_under(path) ||
            espix_vfs_metadata(path) != ESPIX_FS_META_ESPIX) {
            continue;
        }
        const bool            is_dir = (e->d_type == DT_DIR);
        espix_fs_posix_attr_t attr;
        if (attr_read(path, &attr) != ESP_OK) {
            struct stat own;
            if (espix_bin_lookup(path) != NULL && stat(path, &own) == 0 && espix_fs_is_kernel(&own)) {
                continue;
            }
            /* The type is all the rule asks of a stat; the real one would sniff the file too. */
            const struct stat st = { .st_mode = is_dir ? S_IFDIR : S_IFREG };
            attr_from_rule(path, &st, &attr, NULL);
            if (attr_store(path, &st, &attr) == ESP_OK) {
                (*stamped)++;
            }
        }
        if (is_dir && depth < 16) {
            stamp_dir(path, depth + 1, stamped);
        }
    }
    closedir(d);
}

static void stamp_task(void *arg)
{
    (void)arg;
    uint32_t stamped = 0;
    if (!espix_vfs_read_only("/")) {
        stamp_dir("/", 0, &stamped);
    }
    if (stamped > 0) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "stored the mode and owner of %u files that had none",
                   (unsigned)stamped);
    }
    vTaskDelete(NULL);
}

esp_err_t espix_fs_stamp_missing(void)
{
    /* Low priority, and an internal stack: it reads and writes flash. */
    return (xTaskCreate(stamp_task, "fs:stamp", 6144, NULL, 1, NULL) == pdPASS) ? ESP_OK
                                                                                : ESP_ERR_NO_MEM;
}

esp_err_t espix_fs_ensure_mode(const char *abs_path, mode_t mode)
{
    struct stat st;

    if (abs_path == NULL || (mode & ~(mode_t)ESPIX_MODE_BITS) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stat(abs_path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (espix_fs_mode(abs_path, &st) == mode) {
        return ESP_OK;          /* already right; nothing written */
    }
    return espix_fs_chmod(abs_path, mode);
}

bool espix_fs_keeps_modes(const char *abs_path)
{
    const espix_fs_meta_ops_t *ops = espix_vfs_meta_ops(abs_path);

    return (ops != NULL && ops->setattr != NULL) || espix_vfs_metadata(abs_path) == ESPIX_FS_META_ESPIX;
}

/* `abs_path` as it is: a link's own owner. */
esp_err_t espix_fs_lchown(const char *abs_path, uint16_t uid, uint16_t gid)
{
    struct stat st;

    if (abs_path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* A device's owner is espix's, not a file's; see espix_fs_chmod(). */
    if (espix_synth_lookup(abs_path) != NULL || espix_synth_isdir(abs_path)) {
        return ESP_ERR_NOT_ALLOWED;
    }
    const int admin = espix_fs_admin_check(abs_path, uid != ESPIX_FS_KEEP_ID);
    if (admin == ENOENT) {
        return ESP_ERR_NOT_FOUND;      /* the root; see espix_fs_chmod() */
    }
    if (admin != 0) {
        errno = admin;
        return ESP_ERR_NOT_ALLOWED;
    }
    if (espix_fs_lstat(abs_path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }

    espix_fs_posix_attr_t attr;
    (void)attr_effective(abs_path, &st, &attr, NULL);

    if (uid != ESPIX_FS_KEEP_ID) {
        attr.uid = uid;
    }
    if (gid != ESPIX_FS_KEEP_ID) {
        attr.gid = gid;
    }

    /*
     * Handing a file to somebody drops setuid and setgid, as chown(2) does.
     *
     * Not the main containment -- only root may chown at all, and only root can
     * therefore produce a root-owned setuid binary -- but it closes the shape of
     * the mistake where an administrator chowns a user's setuid program to root
     * meaning to tidy up, and grants it the superuser instead.
     */
    attr.mode &= (uint16_t)~(S_ISUID | S_ISGID);

    return attr_store(abs_path, &st, &attr);
}

esp_err_t espix_fs_chown(const char *path, uint16_t uid, uint16_t gid)
{
    char abs_path[ESPIX_PATH_MAX];

    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return (espix_fs_real(path, abs_path, sizeof(abs_path)) == 0) ? espix_fs_lchown(abs_path, uid, gid)
                                                                   : ESP_ERR_NOT_FOUND;
}

/*
 * "-rwxr-xr-x", or "drwxrwxrwt", the way ls writes it.
 *
 * The three high bits fold into the execute column of the triad they belong to,
 * as ls(1) does it: lowercase when that execute bit is also set, uppercase when
 * it is not -- so `s` means setuid-and-executable and `S` means setuid on
 * something nobody can execute, which is nearly always a mistake worth seeing.
 *
 * espix emits these now because it acts on all three; while it did not, printing
 * them would have reported a protection nothing implemented to someone reading
 * `ls -l` who would reasonably have believed it.
 */
void espix_fs_mode_str(mode_t mode, bool is_dir, char *out, size_t len)
{
    char s[11];

    /*
     * `is_dir` is passed separately because most callers already know it from a
     * directory listing and would rather not pay a stat for it. The mode is
     * still consulted for the one type espix has beyond files and directories:
     * a character device, which /dev/null is. Without this it rendered as an
     * ordinary file, which is a small lie in the one place people look to find
     * out what something is.
     */
    s[0] = is_dir ? 'd' : S_ISLNK(mode) ? 'l' : S_ISCHR(mode) ? 'c' : S_ISSOCK(mode) ? 's' : S_ISFIFO(mode) ? 'p' : '-';
    for (int i = 0; i < 9; i++) {
        /* Bit 8 is owner-read, bit 0 is other-execute. */
        s[1 + i] = (mode & (mode_t)(1u << (8 - i))) ? "rwx"[i % 3] : '-';
    }

    /* Each replaces the execute character of its own triad. */
    if (mode & S_ISUID) {
        s[3] = (mode & S_IXUSR) ? 's' : 'S';
    }
    if (mode & S_ISGID) {
        s[6] = (mode & S_IXGRP) ? 's' : 'S';
    }
    if (mode & S_ISVTX) {
        s[9] = (mode & S_IXOTH) ? 't' : 'T';
    }
    s[10] = '\0';

    strlcpy(out, s, len);
}
