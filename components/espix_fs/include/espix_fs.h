/*
 * espix root filesystem.
 *
 * espix registers its *own* VFS as the fallback (empty base path), which makes
 * it the real root: paths are /bin/hello, /etc/hostname, /home/... rather than
 * /storage/bin/hello. ESP-IDF documents the empty-base-path case explicitly
 * ("a fallback VFS ... will handle paths which are not matched by any other
 * registered VFS"), so device VFSes such as /dev/uart keep working via
 * longest-prefix match.
 *
 * LittleFS sits underneath, mounted but registered at no path at all, reached
 * through a pointer rather than a name -- see vfs.c. That is what puts espix on
 * the path of every file call in the system, an app's fopen() included, which
 * is where a permission check belongs and where it was previously impossible.
 */
#pragma once

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <utime.h>

#include "esp_blockdev.h"
#include "esp_err.h"

#include "espix_kernel.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Partition label the rootfs lives on — must match partitions.csv. */
#define ESPIX_FS_ROOT_PARTITION "storage"

typedef struct {
    size_t total_bytes;
    size_t used_bytes;
} espix_fs_info_t;

/*
 * Mount the rootfs and ensure the standard directory skeleton exists. A blank
 * partition is formatted first. One holding a filesystem that will not mount
 * is left alone: the root is then an empty, read-only "/" (ESPIX_FS_ROOT_ABSENT)
 * and this still returns ESP_OK.
 */
esp_err_t espix_fs_mount_root(void);

/* Store the rule's mode and owner on every rootfs entry that has no record, in a
 * low-priority task, once accounts are loaded: stat() then reads the record
 * rather than opening the file to look for an ELF header. */
esp_err_t espix_fs_stamp_missing(void);

typedef enum {
    ESPIX_FS_ROOT_ABSENT,   /* the rootfs would not mount */
    ESPIX_FS_ROOT_RO,       /* mounted; changes answer EROFS */
    ESPIX_FS_ROOT_RW,
} espix_fs_root_t;

espix_fs_root_t espix_fs_root_state(void);

/*
 * `mount -o remount,ro|rw /`. Read-write mounts littlefs again from flash:
 * ESP_ERR_INVALID_STATE while a file or directory is open on it, ESP_FAIL (with
 * errno) if it will not mount, after which the root is absent. ESP_ERR_NOT_FOUND
 * when there is no rootfs to remount.
 */
esp_err_t espix_fs_remount_root(bool read_only);

/* True when the partition has never been formatted (its first blocks are erased). */
bool espix_fs_partition_blank(const char *label);

/*
 * Create an empty littlefs on the rootfs partition. ESP_ERR_INVALID_STATE while
 * it is mounted, ESP_ERR_NOT_FOUND for any other label.
 */
esp_err_t espix_fs_mkfs(const char *label);

/*
 * Replace a whole file so that a failure leaves the old one: write <path>.tmp
 * through the FILE this opens, then espix_fs_replace_close() fsyncs it, gives
 * it the old file's mode and owner, and renames it over <path>. On failure the
 * temporary is removed and errno says why. `tmp` holds its name between the two.
 */
FILE *espix_fs_replace_open(const char *path, char *tmp, size_t tmp_len);
esp_err_t espix_fs_replace_close(FILE *f, const char *tmp, const char *path);

/*
 * The metadata of the entry the last readdir returned on a mounted volume.
 *
 * A caller that gets only a name from readdir() would need a stat to describe
 * it, and a stat on an exFAT volume scans the directory -- so a listing that
 * wanted attributes would pay a scan per entry. The walk already read them.
 */
typedef struct {
    uint32_t size;
    uint16_t date;      /* FatFs form: see the conversion in fat.c */
    uint16_t time;
    uint8_t  attr;
} espix_fs_entry_info_t;

bool espix_fs_last_entry(espix_fs_entry_info_t *out);

esp_err_t espix_fs_stat_root(espix_fs_info_t *out);

/* The same of /run, whose files are in memory. */
void espix_fs_stat_mem(uint64_t *total, uint64_t *avail);

/* An open file there that has no name, or -1 with errno: memfd_create(). */
int espix_fs_memfile(void);

/* rename(), but EEXIST when there is something by the new name: Linux's RENAME_NOREPLACE. */
int espix_fs_rename_new(const char *src, const char *dst);

/* rm -r, as far as it goes; no link is followed. */
void espix_fs_remove_tree(const char *path);

bool espix_fs_is_mounted(void);

/* One more for every change the VFS makes to a name or a file's contents: a poller that sees
 * the number it saw last knows nothing it could look for has changed. */
uint32_t espix_fs_changes(void);

/* A file's number. The libc's st_ino has 16 bits of it, so all of it is in the stat's spare words. */
static inline uint64_t espix_fs_ino(const struct stat *st)
{
    uint64_t ino;
    memcpy(&ino, st->st_spare4, sizeof(ino));
    return ino;
}

static inline void espix_fs_set_ino(struct stat *st, uint64_t ino)
{
    memcpy(st->st_spare4, &ino, sizeof(ino));
    st->st_ino = (ino_t)ino;
}

/* The same of `de`, the entry readdir() gave last. */
uint64_t espix_fs_entry_ino(DIR *dir, const struct dirent *de);

/* Everything stat() is kept for is looked up again: a mount came or went, or whose files are whose changed. */
void espix_fs_forget_names(void);

/*
 * Mount table shape: the root plus three, from components/espix_fs/vfs.c. A
 * caller keeping its own per-mount records sizes them with this, so the two
 * cannot drift apart.
 */
#define ESPIX_FS_MAX_MOUNTS 4

/* What a mount does not allow, in Linux's values: its MS_ and ST_ ones. */
#define ESPIX_FS_RDONLY 1u
#define ESPIX_FS_NOSUID 2u      /* a program's set-id bits do not count */
#define ESPIX_FS_NOEXEC 8u      /* nothing on it runs */

/* What is mounted where. */
typedef struct {
    char     path[32];
    char     dev[16];           /* "sda1" */
    char     type[12];          /* lsblk's name for its filesystem */
    uint32_t flags;             /* ESPIX_FS_RDONLY and so on */
    /* For a filesystem that keeps no owners or modes: whose its files are, and what 0777 loses. */
    uint16_t uid, gid;
    uint16_t fmask, dmask;
} espix_fs_mount_t;

/* Whether there is a driver for a filesystem: "vfat", "ext4". */
bool espix_fs_has_type(const char *type);

/* "rw", or "ro,nosuid": /proc/mounts' words for flags. */
const char *espix_fs_flag_names(uint32_t flags, char buf[24]);

/* The flags of the mount that a stat()ed file is on. */
uint32_t espix_fs_mount_flags(const struct stat *st);

/*
 * Mount the FAT filesystem on `dev` as `m` says -- the second filesystem in the
 * namespace, and the first one that is not littlefs.
 *
 * Reached through espix's own VFS like the root, so a permission check applies
 * there too; see components/espix_fs/fat.c and tools/patch-fatfs.py for what
 * that costs. `m->path` is the *mount point*: the caller is expected to have made
 * it, and its contents are hidden for as long as the mount lasts, exactly as on
 * any Unix.
 *
 * The block device stays the caller's -- this never releases the handle, because
 * a whole disk and a partition view over one are both mountable and only the
 * caller knows which it made. Release it after espix_fs_unmount_fat().
 *
 * `m->uid` and `m->gid` own everything the volume holds, because FAT keeps
 * no ownership of its own: the uid= and gid= Linux gives a removable volume, so
 * the person who plugged the stick in can write to it.
 *
 * Never formats: a volume that does not mount is reported, not overwritten.
 */
esp_err_t espix_fs_mount_fat(const espix_fs_mount_t *m, esp_blockdev_handle_t dev);

/*
 * Unmount it. ESP_ERR_INVALID_STATE while a file or directory is still open on
 * the mount -- a lower filesystem's fd cannot be revoked, so the caller has to
 * close up first.
 */
esp_err_t espix_fs_unmount_fat(const char *path);

/*
 * The device a mount came from has been unplugged.
 *
 * The mount is *marked*, not removed: it keeps claiming its paths so they do not
 * quietly start resolving inside the rootfs, and every operation on it fails
 * instead of reaching a filesystem whose block device espix_usb has already
 * released. Unmount it afterwards to give the rest back -- espix_fs_unmount_fat()
 * knows not to sync a volume whose device is gone.
 */
esp_err_t espix_fs_mount_dead(const char *path);

/*
 * How much of a mounted FAT volume is left, in bytes.
 *
 * ESP_ERR_NOT_FOUND for a path that is not a mount of espix's, and an error for
 * one whose device has been pulled -- a volume marked dead will not answer, since
 * asking would mean reading through a block device espix_usb has released.
 */
esp_err_t espix_fs_stat_fat(const char *path, uint64_t *total,
                            uint64_t *free_bytes);

#if CONFIG_ESPIX_FS_EXT4
/*
 * Mount the ext2/3/4 filesystem on `dev` as `m` says.
 *
 * Same contract as espix_fs_mount_fat() above -- reached through espix's VFS, the
 * block device stays the caller's, never formats -- with two differences that
 * matter to a caller.
 *
 * ESPIX_FS_RDONLY is what lwext4 mounts with, and the driver refuses every mutating
 * operation with EROFS on its own, so the mount and the refusals cannot disagree.
 * A writable mount is the caller's decision rather than a default: an ext volume is
 * usually somebody's own data, and writes to one go through the port's experimental
 * extent implementation (components/esp_lwext4/doc/CAVEATS.md). A writable mount
 * also needs the volume to have a journal -- lwext4's, started here -- and answers
 * ESP_ERR_NOT_SUPPORTED when it does not, rather than quietly mounting read-only.
 *
 * `m->uid` and `m->gid` are not used: ext's inodes carry a uid, a gid and a mode,
 * and those are what stat answers and what the permission check enforces. chmod and
 * chown refuse until the mount is writable, because changing an inode needs one.
 */
esp_err_t espix_fs_mount_ext(const espix_fs_mount_t *m, esp_blockdev_handle_t dev);

/* Replay the journal of the ext volume on `dev` if a crash or a pull left one,
 * writing to `dev`: a read-only mount calls it first, on a writable view, as Linux
 * enables writes for recovery. ESP_OK when there was nothing to replay. */
esp_err_t espix_fs_ext_replay(const char *path, esp_blockdev_handle_t dev);

/* Unmount it, and the same ESP_ERR_INVALID_STATE while something is still open
 * on it. A pulled device's volume unmounts too; its writes just fail. */
esp_err_t espix_fs_unmount_ext(const char *path);

/* sync(2): every open file flushed through its filesystem, then every ext volume's cache. */
void espix_fs_sync_all(void);

/* How much of a mounted ext volume is left, in bytes. ext4_mount_point_stats()
 * answers it, so unlike the FAT side there is no arithmetic here to get wrong. */
esp_err_t espix_fs_stat_ext(const char *path, uint64_t *total,
                            uint64_t *free_bytes);
#endif

/*
 * The nth mount, for a caller that walks them: `df` prints a row per volume.
 * Index 0 is the first mount, not the root: the root is not a mount of
 * anything, and its usage comes from espix_fs_stat_root(). ESP_ERR_NOT_FOUND
 * past the last one.
 */
esp_err_t espix_fs_mount_info(size_t index, espix_fs_mount_t *out);

/*
 * A block device view over a partition of `parent`, for mounting `sda1` rather
 * than `sda`. Released with its own ops->release, which frees the view and
 * leaves the parent alone -- the parent belongs to whoever made it.
 *
 * IDF's esp_blockdev_generic_partition_get() asserts where this returns an
 * error; see part.c.
 *
 * `readonly` marks the *view*, not the parent: this is how a read-only mount is
 * carried, because the only handle espix owns here is the view. The USB disk
 * handle is cached and shared, so a flag set on it would outlive the mount and
 * make every later mount of the same disk read-only as well. A view over the
 * whole disk is equally valid for that reason -- start 0, size the disk -- when
 * the caller wants the flag and nothing to slice.
 */
esp_err_t espix_fs_partition_view(esp_blockdev_handle_t parent, uint64_t start,
                                  uint64_t size, bool readonly,
                                  esp_blockdev_handle_t *out);

/*
 * Give a block device a name in /dev, or take it away: "sda" for a disk, "sda1"
 * for a partition of one.
 *
 * These exist so a device has the name every other system gives it -- `ls /dev`
 * lists them, `stat` reports the medium's size, `mount /dev/sda1` works -- and
 * so a mount point can be found without knowing anything about the driver
 * underneath. Opening one is refused: raw sector access would have to know which
 * device it holds and whether it is mounted, so it is a feature of its own
 * rather than something to fake here.
 *
 * Registered by whoever knows about both halves, since nothing in espix_fs knows
 * what USB is and espix_usb knows nothing about the VFS. A name that already
 * exists is updated rather than duplicated, and both calls are safe from any
 * task: the pool is locked because a session can be listing /dev meanwhile.
 */
esp_err_t espix_dev_register_block(const char *name, uint64_t size);

/*
 * The per-process wake descriptor (R-P6.6): an eventfd that a signal writes so
 * a process blocked in select() returns. espix_fs_wake_init() registers IDF's
 * eventfd VFS and must run once, at mount; the rest are the lifecycle a process
 * needs -- create at spawn, notify on a signal, drain and close.
 */
esp_err_t espix_fs_wake_init(void);
int       espix_fs_wake_create(void);
int       espix_fs_wake_notify(int fd);
int       espix_fs_wake_drain(int fd);
void      espix_fs_wake_close(int fd);
void espix_dev_unregister_block(const char *name);

/*
 * Resolve `path` against `cwd` into `out` (absolute, no "." or ".." segments,
 * no trailing slash except for "/" itself). Used by every shell command that
 * takes a path, so relative paths behave the same everywhere.
 *
 * Symbolic links stay as they are, but for one that a ".." leaves, or that a
 * slash ends: those name what the link leads to.
 */
esp_err_t espix_fs_resolve(const char *cwd, const char *path,
                           char *out, size_t out_len);

/*
 * Symbolic links. Every call that takes a path follows them, 40 at most; one
 * that makes, removes or renames a name takes the last part of it as it is, and
 * so do these. 0 or a length, or -1 with errno.
 */
int     espix_fs_lstat(const char *path, struct stat *st);
int     espix_fs_symlink(const char *target, const char *path);
ssize_t espix_fs_readlink(const char *path, char *buf, size_t len);     /* ended with a NUL */
int     espix_fs_lutime(const char *path, const struct utimbuf *times);
/* The path without links that `path` leads to, there or not. */
int     espix_fs_real(const char *path, char *out, size_t len);
int     espix_fs_real_parent(const char *path, char *out, size_t len);      /* all but its last name */

/*
 * A Unix socket's name (S_IFSOCK in `mode`) or a named pipe (S_IFIFO): made, with a number of its own, and the
 * number behind a socket the caller may write to, or a pipe it may open so. 0, or -1 with errno: EEXIST for a
 * name that is taken, ECONNREFUSED for a file that is no socket, ENXIO for one that is no pipe.
 */
int     espix_fs_mknod(const char *path, mode_t mode, uint64_t *id);
int     espix_fs_sock(const char *path, uint64_t *id);
int     espix_fs_fifo(const char *path, int flags, struct stat *st, uint64_t *id);

/*
 * True if `abs_path` is `dir` or something underneath it. Both must already be
 * absolute and normalised -- espix_fs_resolve() output, in other words.
 *
 * The subtlety worth having in one place is the boundary: a plain prefix match
 * lets /home/esp claim /home/espix, which would hand one account's files to
 * another whose name it happens to begin with. "/" contains everything.
 *
 * Two callers with the same requirement: the owner rule, matching a path
 * against each account's home, and a process's root.
 */
bool espix_fs_within(const char *abs_path, const char *dir);

/* Whether an absolute path is on the root filesystem rather than a mount --
 * the one volume the loader can read. */
bool espix_fs_on_rootfs(const char *abs_path);

/* Recursive delete, used by `rm -r`. */
esp_err_t espix_fs_rm_rf(const char *abs_path);

/* ------------------------------------------------------------------ */
/* File modes                                                          */
/* ------------------------------------------------------------------ */

/*
 * All twelve bits, and every one of them is consulted somewhere.
 *
 * espix stored nine for a long time, on the rule that it will not keep a bit it
 * does not act on -- a mode someone can set and read back but which changes
 * nothing is worse than an error. The other three now have somewhere to be
 * read:
 *
 *   - setuid on a regular file: espix_proc gives the process the file's uid
 *     instead of the launching session's.
 *   - setgid on a regular file: the same for gid.
 *   - sticky on a directory: espix_fs_access_check() lets you remove only what
 *     you own, which is what makes a 1777 /tmp safe to share.
 *
 * The combinations that still mean nothing are refused by name rather than
 * stored and ignored -- setuid or setgid on a *directory*, which Linux uses for
 * group inheritance espix does not implement, and sticky on a *file*, which
 * Linux ignores. See chmod_parse().
 *
 * Worth being honest about what setuid buys here: the S3 has no MMU, so an app
 * already shares the address space with the kernel and setuid is a guardrail
 * against mistakes rather than a boundary against hostile code. It is
 * implemented now because the hardware that makes it a real boundary -- the
 * S31, which has an MMU -- exists.
 */
#define ESPIX_MODE_BITS 07777

/* The nine permission bits alone, where the owner/group/other triads are meant
 * rather than the whole stored mode. */
#define ESPIX_PERM_BITS 0777

/*
 * Where a mode lives when it differs from the rule: a LittleFS user attribute
 * on the file itself, so it moves with a rename and dies with a delete without
 * espix doing anything about either.
 *
 * There is no registry of attribute types -- SPEC.md says as much -- so 0x70
 * is a local choice. The ESP port uses 't' (0x74) for mtime; do not collide.
 *
 * uid and gid were stored from the start and read by nothing, so that filling
 * them in later would cost no rewrite of anything already on disk. This is
 * later: they now carry a real owner, and espix_fs_access_check() compares
 * against them.
 */
#define ESPIX_FS_ATTR_POSIX 0x70

typedef struct __attribute__((packed)) {
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
} espix_fs_posix_attr_t;

/*
 * The mode of `abs_path`: the stored attribute if there is one, else the rule
 * (directories 0755, ELF files 0755, everything else 0644).
 *
 * `st` is an already-taken stat to save a second one -- pass NULL and this
 * takes its own. Returns 0 for a path that does not exist.
 */
mode_t espix_fs_mode(const char *abs_path, const struct stat *st);

/*
 * The owner of `abs_path`: the stored attribute if there is one, else the rule.
 *
 * `st` is an already-taken stat to save a second one, as for espix_fs_mode().
 * Either output pointer may be NULL. A path that does not exist, or a system
 * with no owner rule installed, answers root -- which is also what a zero-filled
 * attribute says, so the absence of information and the presence of uid 0 mean
 * the same thing on purpose.
 */
void espix_fs_owner(const char *abs_path, const struct stat *st,
                    uint16_t *uid, uint16_t *gid);

/*
 * The owner a mount that keeps no ownership of its own answers with: everything
 * a FAT volume holds belongs to whoever mounted it, so uid= and gid= are a
 * property of the mount and not of any name on it.
 *
 * False for a filesystem that stores its own ownership -- ext, and the rootfs
 * through the rule -- where the owner has to come from a stat. Unlike
 * espix_fs_owner() this never touches the filesystem: it is a lookup in the
 * mount table, so a caller listing a directory can ask once for the whole page
 * instead of once per entry.
 */
bool espix_fs_mount_owner(const char *abs_path, uint16_t *uid, uint16_t *gid);

/*
 * Set the owner of an existing path and persist it.
 *
 * Pass ESPIX_FS_KEEP_ID for either field to leave it alone, which is what
 * `chown user` (no group) and `chgrp` need.
 *
 * As with espix_fs_chmod(), an owner the rule already produces removes the
 * attribute rather than storing one, so chowning a file back to where it
 * started leaves no trace.
 */
#define ESPIX_FS_KEEP_ID ((uint16_t)0xFFFF)

esp_err_t espix_fs_chown(const char *abs_path, uint16_t uid, uint16_t gid);
esp_err_t espix_fs_lchown(const char *abs_path, uint16_t uid, uint16_t gid);     /* a link's own */

/*
 * Who owns a path that carries no stored attribute.
 *
 * espix_fs cannot answer this itself: it means reading /etc/passwd, and
 * espix_auth already depends on espix_fs, so the call has to go the other way.
 * espix_auth installs the rule once it has parsed the account file; until then,
 * and if nothing ever installs one, everything belongs to root.
 *
 * Return false to decline, which means root.
 */
typedef bool (*espix_fs_owner_rule_t)(const char *abs_path, uint16_t *uid,
                                      uint16_t *gid);

void espix_fs_set_owner_rule(espix_fs_owner_rule_t rule);

/*
 * Run a stretch of file operations as root, for a component that owns a file
 * the permission check would otherwise keep it out of.
 *
 * espix has no setuid, so there is no way for `passwd` -- a builtin, running
 * with the credentials of whoever typed it -- to rewrite /etc/passwd, and no way
 * for `ls -l` to read a name out of it when it is 0600 root. Unix solves that
 * by making the binary setuid-root. espix solves it by letting the one component
 * that understands the file reach it directly, and keeping everyone else out.
 *
 * Deliberately not a general capability: espix_auth is the only caller, the
 * scope is a few lines around a fopen(), and the pairing is per task, so one
 * session raising privilege cannot affect another. Nest freely; the depth is
 * counted. Anything added here should be able to say why it is not a hole.
 */
void espix_fs_priv_begin(void);
void espix_fs_priv_end(void);

/* An identity, as a permission check sees it. */
typedef struct espix_fs_subject {
    uint16_t uid;
    uint16_t gid;
    uint16_t groups[ESPIX_NGROUPS_MAX];
    uint8_t  ngroups;
} espix_fs_subject_t;

/*
 * Make the calling session's file operations as `who`, which the caller keeps,
 * until the next call; NULL is itself again. For a file server, which answers
 * as its client: Linux's setfsuid().
 */
void espix_fs_act_as(const espix_fs_subject_t *who);

/*
 * Close every file still open on behalf of pid (an espix_pid_t; -1 for none).
 * Called by the process reaper, so it takes the owner as an argument rather
 * than asking who is calling, and it closes through IDF rather than the layer
 * below -- see the note in vfs.c, which is the whole reason this exists.
 */
void espix_fs_fds_close_owned(int32_t pid);
/* The file behind fd is shared by processes that close it themselves (a fork's): no sweep closes it. */
void espix_fs_fd_disown(int fd);

/*
 * Advisory locks, as Linux's (locks.c). A range is held by `process`, any pointer that stands for it, or
 * by fd's open file when that is NULL; `whole` is flock()'s, held by the open file. 0 or -errno: -EAGAIN when
 * another holds it, or with `wait` asleep until it does not, or a signal is due.
 */
typedef enum { ESPIX_LOCK_NONE, ESPIX_LOCK_SHARED, ESPIX_LOCK_EXCLUSIVE } espix_lock_type_t;
typedef struct {
    espix_lock_type_t type;         /* NONE unlocks */
    bool              whole;
    int               whence;
    int64_t           start, len;   /* len 0 for all there is and will be */
    const void       *process;
    int32_t           pid;          /* what the test below tells of the holder; -1 for an open file */
} espix_fs_lock_t;
int  espix_fs_lock(int fd, const espix_fs_lock_t *l, bool wait);
/* The lock in the way of l, in l; type NONE when there is none. */
int  espix_fs_lock_test(int fd, espix_fs_lock_t *l);
/* A process closes one of its descriptors of the file: every lock it holds there goes, whichever it was made by. */
void espix_fs_lock_gone(int fd, const void *process);

/*
 * A mapped file's pages (pages.c): one copy in memory, which every mapping shares and read() and write()
 * keep to. fd is a descriptor the mapping keeps open, and must be one for writing where `write` is set.
 */
/* The memory of `len` bytes from `off`, whole pages, counted for the caller (espix_proc_page_put()). NULL with errno. */
void *espix_fs_page(int fd, uint64_t off, size_t len, bool write);
/* The caller's count of it given back, by where it is in the file. */
void  espix_fs_page_put(int fd, uint64_t off);
/* Pages no mapping holds any more go, after what they changed is written to the file. */
void  espix_fs_pages_trim(int fd);
/* What the mappings changed there, on the disk. 0 or -errno. */
int   espix_fs_msync(int fd, uint64_t off, size_t len);

/* The name of the file behind fd now, whatever it was opened by. False with errno for anything else. */
bool espix_fs_fd_path(int fd, char *out, size_t len);
/* The same for a person to read, as Linux's /proc/<pid>/fd has it: a removed file by the name it had, " (deleted)" after it. */
bool espix_fs_fd_name(int fd, char *out, size_t len);

/*
 * dup(2) and dup2(2) for app descriptors.
 *
 * Both are espix's rather than IDF's: IDF implements neither, and a duplicate
 * is a second IDF descriptor carrying the same espix key, which only espix can
 * arrange. They take and return the app's descriptor, and -1 with errno on
 * failure. Only an espix file key can be duplicated -- a socket or a device fd
 * has no key to share; see the note in vfs.c.
 */
int espix_fs_dup_fd(int fd);
int espix_fs_dup_min_fd(int fd, int min);   /* fcntl(fd, F_DUPFD, min) */
int espix_fs_dup2_fd(int oldfd, int newfd);

/*
 * Whether `abs_path` may be executed: a regular file whose mode has S_IXUSR.
 *
 * This is what the shell gates on. It replaces sniffing the ELF magic at the
 * point of execution -- that test still exists, inside the rule, but it now
 * decides the *default* mode rather than the answer, so `chmod -x` can
 * overrule it.
 */
bool espix_fs_is_executable(const char *abs_path);

/*
 * Set the mode of an existing path and persist it.
 *
 * ESP_ERR_INVALID_ARG for a mode outside ESPIX_MODE_BITS, ESP_ERR_NOT_FOUND if
 * the path does not exist, ESP_FAIL if the filesystem rejected the write.
 *
 * Setting a mode the rule already produces removes the attribute rather than
 * storing it, so this is also how a file returns to having no stored mode.
 */
esp_err_t espix_fs_chmod(const char *abs_path, mode_t mode);

/*
 * Set the mode only if it is not already what it should be.
 *
 * For a component that owns a file and wants it locked down every boot,
 * whether or not this device has ever had it locked down before. The guard is
 * the point: espix_fs_chmod() writes the attribute whenever it differs from
 * the rule, so calling it unconditionally on every boot costs a LittleFS
 * metadata write on every boot -- a block erase, forever, to arrive at the
 * mode the file already had.
 *
 * ESP_OK when the mode already matched and nothing was written.
 */
esp_err_t espix_fs_ensure_mode(const char *abs_path, mode_t mode);

/* Render "-rwxr-xr-x" into `out`. Never emits s, S, t or T. */
void espix_fs_mode_str(mode_t mode, bool is_dir, char *out, size_t len);

/*
 * Read one `key=value` out of a config file under /etc.
 *
 * espix's config files are all the same shape — one `key=value` per line, `#`
 * to end-of-line for comments, leading whitespace ignored, first match wins —
 * because they are meant to be edited with `echo >>` and read with `cat`. This
 * lives here rather than in whichever component happened to need it first, so
 * /etc/wifi.conf, /etc/ntp.conf and whatever comes next all parse identically.
 *
 * Returns false if the file is absent or the key is not in it, which callers
 * are expected to treat as "unconfigured" rather than as an error.
 */
bool espix_fs_conf_get(const char *path, const char *key,
                       char *out, size_t len);

/*
 * The programs that are functions of the kernel, shown in /bin wherever no file has the name (bin.c).
 * `text` fills buf with what reading the entry gives, about the program `key`; called at boot, once a name.
 */
#define ESPIX_FS_BIN_MAX 160
typedef size_t (*espix_fs_bin_text_t)(char *buf, size_t cap, int32_t key);
esp_err_t espix_fs_bin_add(const char *name, espix_fs_bin_text_t text, int32_t key);

/* The kernel's own files, shown read-only in `dir`: at boot, for one directory. The array stays the caller's. */
typedef struct {
    const char *name, *text;
} espix_fs_text_t;
esp_err_t espix_fs_texts_add(const char *dir, const espix_fs_text_t *files, int n);

/* Whether a stat() answered for one of the programs above rather than for a file: st_rdev says so. */
#define ESPIX_FS_RDEV_KERNEL 0x4b45
bool espix_fs_is_kernel(const struct stat *st);

#ifdef __cplusplus
}
#endif
