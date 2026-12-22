/*
 * espix's VFS: the root of the namespace, stacked on littlefs.
 *
 * Why this exists at all
 * ----------------------
 * Every file call in the system -- from a shell command or from an app loaded
 * off the filesystem -- goes through ESP-IDF's VFS, which routes by path prefix
 * to whichever driver registered it. espix used to register joltwallet's
 * littlefs port at "" (the fallback, which is what makes a filesystem the root)
 * and live above it. That left espix with nowhere to stand: an app calls
 * fopen(), libc calls the VFS, the VFS calls the port, and no espix code runs
 * on the path at all.
 *
 * So permissions could not be enforced -- checking in `cat` alone is a boundary
 * you step around by running a program. This is exactly why NuttX enforces file
 * permissions and espix could not: NuttX owns its VFS.
 *
 * Linux and NuttX both check permissions in the *VFS*, not in filesystems --
 * inode_permission()/generic_permission() decide, while ext4 and btrfs carry no
 * permission checks and merely supply i_mode/i_uid/i_gid. So espix registers
 * this VFS as the root, and the filesystem sits underneath it.
 *
 * Stacked by pointer, not by path
 * -------------------------------
 * The obvious way to reach the layer below is to give it a base path --
 * mount littlefs at "/.lfs", and rewrite "/etc/hostname" to
 * "/.lfs/etc/hostname". That works, and it publishes a second name for the
 * root: anything spelling "/.lfs/..." addresses the filesystem with these
 * checks skipped.
 *
 * A stackable filesystem does not route through the namespace; it holds a
 * pointer to the layer below. esp_littlefs_mount() (see
 * tools/patch-littlefs.py) mounts without registering a base path and hands
 * back the driver's ops and context, so littlefs is live and addressable by no
 * path at all. Three things fall out: no second name, no path translation --
 * the port wants a mount-relative path and espix's base is "", so paths pass
 * through unchanged -- and no DIR wrapper, because nothing re-enters the VFS.
 *
 * On DIR handles: esp_vfs_opendir() stamps dd_vfs_idx on whatever pointer comes
 * back, so the handle littlefs returns gets marked as belonging to this VFS.
 * That is harmless here precisely because forwarding is a direct call: the
 * port's readdir casts the pointer to its own type and never reads that field.
 * Routing through a path instead would have sent readdir back into this file,
 * forever.
 *
 * Every op degrades rather than crashing if the layer below lacks it: the port
 * populates truncate, ftruncate and utime behind Kconfig, and `access` and
 * `link` not at all. Checking the pointer at call time beats duplicating its
 * #ifdefs here and being wrong later.
 */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"

#include "esp_attr.h"
#include "esp_littlefs.h"
#include "esp_vfs.h"
#include "esp_vfs_ops.h"

/*
 * IDF's reverse lookup: given a descriptor, whose file it is. Declared here
 * because the header they live in (vfs's private_include/esp_vfs_private.h) is
 * not on a dependent component's include path -- PRIV_INCLUDE_DIRS are private
 * to the component that names them -- and these two are how
 * espix_fs_fds_close_owned() turns a reaped key back into the descriptor IDF
 * allocated for it, which is the only way IDF's own entry is released.
 *
 * Both are non-static in vfs.c and exported by libvfs.a (its linker fragment
 * restricts only two select-related symbols). The opaque pointer is IDF's
 * vfs_entry_t, which only ever travels from one of these calls into the other.
 */
const void *get_vfs_for_fd(int fd);
int get_local_fd(const void *vfs, int fd);

/* The two the fd table itself is written through. register_fd() hands back
 * the lowest free descriptor, which is what dup() wants and what dup2() has to
 * work around; unregister_fd() releases a non-permanent entry without calling
 * into the VFS at all. */
int  register_fd(int vfs_index, int local_fd, bool permanent);
void unregister_fd(int fd);

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"

#include "espix_fs_priv.h"

#define TAG "fs"

/*
 * The layers below, one entry per mount.
 *
 * A struct passed as the VFS context rather than file-scope statics, because
 * `mount` was on the roadmap and a second mount would otherwise mean unpicking
 * this. That second mount has arrived, so the struct grew a prefix: entry 0 is
 * the root (prefix ""), and a path goes to the longest prefix that claims it.
 *
 * The context handed to esp_vfs_register_fs() is entry 0 and says nothing about
 * which mount a call belongs to, so each op picks its mount by path, by fd or by
 * directory handle -- whichever the call carries.
 */
typedef struct {
    const esp_vfs_fs_ops_t  *ops;
    const esp_vfs_dir_ops_t *dir;
    void                    *ctx;
    char                     prefix[ESPIX_FS_PREFIX_MAX];
    size_t                   len;
    /* Where this mount's modes and owners come from. See espix_fs_meta_t. */
    espix_fs_meta_t          metadata;
    /* How to change them there, or NULL. See espix_fs_meta_ops_t. */
    const espix_fs_meta_ops_t *meta;
    bool                     used;
    /*
     * Who owns what a metadata-less mount holds -- the uid and gid of whoever
     * mounted it, the shape Linux gives a removable volume with uid= and gid=.
     * ESPIX_FS_OWNER_RULE for the root and for anything that carries ownership of
     * its own: those keep answering from the rule, as they always have.
     */
    uint16_t                 owner_uid;
    uint16_t                 owner_gid;
    /*
     * True once the device this mount came from has been unplugged.
     *
     * The block device belongs to espix_usb, which releases it on detach, so
     * from that moment on the filesystem below is holding a freed pointer and
     * any call into it is a use-after-free. A dead mount stays in the table --
     * its paths must keep *existing* rather than falling through to the rootfs --
     * but every lookup returns s_dead instead, whose ops are all NULL, and the
     * NO_LOWER() checks that were already there answer ENOSYS.
     *
     * Cheap on purpose: nothing in the op path had to change to become safe.
     */
    bool                     dead;
    /* Changes answer EROFS: the root with no filesystem, or after a flash error. */
    bool                     read_only;
} lower_t;

static lower_t s_mounts[ESPIX_FS_MAX_MOUNTS];

/*
 * What a path under a pulled volume reaches.
 *
 * The tables are empty rather than absent, and that distinction is the whole
 * thing: every op in this file is written `l->ops->open_p` / `l->dir->opendir_p`,
 * and NO_LOWER() tests the function pointer -- so a NULL table is dereferenced
 * before anything can decide there is nothing to call. That is a crash, and it is
 * what running the open-file pull test showed: `cat` on a mount kept dead died
 * here, where the prediction had been a quiet refusal.
 *
 * The mount is kept and marked (`dead`) rather than removed, so paths under it
 * keep existing instead of falling through to the rootfs.
 *
 * Every operation on it fails with EIO (nolower()), as on Linux.
 */
static const esp_vfs_fs_ops_t  s_dead_ops;
static const esp_vfs_dir_ops_t s_dead_dir;

static const lower_t s_dead = {
    .ops  = &s_dead_ops,
    .dir  = &s_dead_dir,
    .dead = true,
};

/*
 * Mounts are added and removed while other sessions are opening files, so the
 * table is read and written under a spinlock. Every critical section below is a
 * handful of instructions and none of them blocks.
 */
static portMUX_TYPE s_mount_lock = portMUX_INITIALIZER_UNLOCKED;

/*
 * The fds this VFS has handed out, and what each one belongs to.
 *
 * An fd carries no path, so which mount it belongs to has to be remembered --
 * but the *number* cannot be the lower filesystem's own. FatFs and the littlefs
 * port both count from zero, espix calls their ops directly rather than through
 * esp_vfs, and two files on two filesystems would then share one entry: a close
 * of one clears it and the next read of the other is answered EBADF. Measured,
 * and written up in docs/KNOWN-ISSUES.md.
 *
 * So espix hands out numbers of its own, and they travel as `local_fd`: IDF
 * stores whatever the driver returns in that field verbatim (vfs.c:764) and
 * gives it back on every call. Nothing has to be registered for it, which is the
 * point -- IDF's path-based open makes its own entry for the caller's fd and its
 * close releases that one, so one entry per open is the whole cost.
 *
 * Registering a second one was a bug in both directions. An entry per open that
 * nothing freed, because esp_vfs_unregister_fd() refuses entries that are not
 * permanent (vfs.c:679); and, to free it, an unregister call from inside this
 * VFS's close -- which runs under whatever locks the caller holds. lwIP holds a
 * spinlock when it closes a socket, and taking a mutex from there asserts. Both
 * rules are in docs/ARCHITECTURE.md, Platform rules.
 *
 * The range sits below the device fds, which are handed out directly and never
 * appear here.
 */
#define ESPIX_FS_FD_BASE 128
#define ESPIX_FS_FD_MAX  96
_Static_assert(ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX <= ESPIX_SYNTH_FD_BASE, "a file's key would be a device's");

typedef struct {
    int         lower_fd;   /* the number the layer below knows it by, -1 = free */
    uint8_t     mount;      /* index into s_mounts, +1 */

    /*
     * The process that opened it, or ESPIX_PID_NONE for the shell's own. A
     * process that is killed never runs its own close(), and the descriptor
     * IDF allocated for the file would never be released -- so this is what
     * lets the reaper find what it left open. Pids are never reused, so a
     * recycled process cannot inherit a dead one's files.
     */
    espix_pid_t owner;

    /*
     * How many IDF descriptors share this one open file. dup()/dup2() give
     * the second descriptor the *same* key, because the two must share the
     * file offset -- and the layer below is closed only when the last of them
     * goes away. Without this the first close() would close the file
     * underneath the other descriptor, and the second would be EBADF on a
     * slot already freed.
     */
    int         refs;

    uint32_t    path;       /* path_hash() of the name it was opened by */
    bool        unsynced;   /* written since its last sync */
    int         flags;      /* F_GETFL's answer */
} fd_slot_t;

static EXT_RAM_BSS_ATTR fd_slot_t s_fds[ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX];

/*
 * IDF's descriptor-table entry, copied from vfs's private esp_vfs_private.h.
 *
 * dup()/dup2() install a second descriptor for a file espix already holds, and
 * register_fd() needs the *index of the VFS that owns it*. No exported call
 * turns a descriptor into its index, so this reads vfs_index straight out of
 * the entry. The definition is copied verbatim rather than reconstructed so
 * the layout cannot drift; the key itself still comes from get_local_fd().
 */
typedef struct {
    bool    permanent          : 1;
    bool    has_pending_close  : 1;
    bool    has_pending_select : 1;
    uint8_t _reserved          : 5;
    int8_t  vfs_index;
    uint8_t local_fd;
} espix_fd_entry_t;

const espix_fd_entry_t *get_fd_entry(int fd);

/*
 * Every slot starts free, and the sentinel is -1 rather than 0: a zeroed table
 * would otherwise say every fd is live with mount index 0, which is one before
 * the root. Done here rather than with an initialiser because C has no way to
 * write a designated value for a whole array.
 */
static void fd_table_init(void)
{
    for (size_t i = 0; i < sizeof(s_fds) / sizeof(s_fds[0]); i++) {
        s_fds[i].lower_fd = -1;
        s_fds[i].owner    = ESPIX_PID_NONE;
    }
}

/* True for a number this VFS handed out. Device fds are above the range and
 * never reach the table. */
static bool fd_ours(int fd)
{
    return fd >= ESPIX_FS_FD_BASE && fd < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX;
}

static bool fd_slot_get(int fd, fd_slot_t *out)
{
    if (!fd_ours(fd)) {
        return false;
    }

    bool ours = false;
    portENTER_CRITICAL(&s_mount_lock);
    if (s_fds[fd].lower_fd >= 0) {
        *out = s_fds[fd];
        ours = true;
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return ours;
}
#define ESPIX_FS_DIRS  8
static struct {
    DIR    *dirp;
    uint8_t mount;                 /* index + 1 */
} s_dir_map[ESPIX_FS_DIRS];

/*
 * Longest prefix wins, and a prefix only claims a path it matches whole -- so
 * "/mnt" does not take "/mntx". The root is the fallback rather than a candidate:
 * it is what every path reaches when nothing longer matches.
 */
static const lower_t *mount_by_path(const char *abs_path)
{
    const lower_t *best = &s_mounts[0];
    size_t         best_len = 0;
    const size_t   path_len = strlen(abs_path);

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        const lower_t *m = &s_mounts[i];
        if (!m->used || m->len <= best_len || m->len > path_len) {
            continue;
        }
        if (strncmp(abs_path, m->prefix, m->len) == 0 &&
            (abs_path[m->len] == '\0' || abs_path[m->len] == '/')) {
            best = m;
            best_len = m->len;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    /* A dead mount still claims its paths -- see `dead` -- but answers with the
     * sentinel, so nothing below it is called. */
    return best->dead ? &s_dead : best;
}

/* The layer below a fd espix handed out. The sentinel when the device has gone,
 * which is what makes every op refuse without touching it. */
static const lower_t *mount_of_slot(const fd_slot_t *s)
{
    const lower_t *l = &s_mounts[s->mount - 1];
    return l->dead ? &s_dead : l;
}

/*
 * The device behind a mount has gone. Called from the USB side's detach hook,
 * through the command layer, which is where the name-to-path association lives.
 *
 * Marked, not removed: the mount has to keep claiming its paths, so they do not
 * quietly start resolving inside the rootfs, and a file somebody still holds has
 * to fail rather than read freed memory. Tearing it down is
 * espix_fs_unmount_fat()'s job, which skips the volume sync for a dead mount --
 * that sync is the write which would go through the freed block device.
 */
esp_err_t espix_fs_mount_dead(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, path) == 0) {
            s_mounts[i].dead = true;
            portEXIT_CRITICAL(&s_mount_lock);
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "%s: the device was removed; it answers no more", path);
            return ESP_OK;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return ESP_ERR_NOT_FOUND;
}

/* Whether a mount has been marked dead, for fat.c's unmount to ask before it
 * syncs a volume whose device is gone. */
bool espix_vfs_mount_dead(const char *path)
{
    bool dead = false;

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, path) == 0) {
            dead = s_mounts[i].dead;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return dead;
}

/*
 * The nth mount, for a caller that walks them -- `df` printing a row per volume.
 *
 * Index 0 is the first *mount* rather than the root: the root is not a mount of
 * anything, and its usage comes from espix_fs_stat_root().
 */
esp_err_t espix_fs_mount_at(size_t index, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t    seen  = 0;
    esp_err_t found = ESP_ERR_NOT_FOUND;

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (!s_mounts[i].used) {
            continue;
        }
        if (seen++ == index) {
            strlcpy(out, s_mounts[i].prefix, out_len);
            found = ESP_OK;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return found;
}

/*
 * A number for a file just opened below, out of espix's own range, or -1.
 *
 * Nothing is registered with IDF for it: the number travels as `local_fd`, IDF
 * stores that verbatim and hands it back on every op, and IDF's path-based open
 * makes the one table entry the caller's fd needs. See the comment on s_fds.
 */
static int fd_slot_alloc(int lower_fd, const lower_t *mount, uint32_t path, int flags)
{
    /*
     * Only a mount that lives in the array has an index. A dead one is answered
     * by the sentinel, which is a different object, so `mount - s_mounts` on it
     * is meaningless -- and the nonsense index stored here would come back out of
     * mount_of_slot() as a wild pointer. That is a crash, not a wrong answer, so
     * it is refused before the arithmetic rather than after.
     */
    if (mount->dead) {
        return -1;
    }

    int fd = -1;

    /*
     * Whose it is, asked once and before the lock: the answer walks the process
     * table, and the loop below is a critical section. A caller that is not a
     * process -- the console, a session's own redirect -- records none, and its
     * files stay the shell's to close, as they always were.
     */
    const espix_pid_t owner = espix_proc_self_pid();

    portENTER_CRITICAL(&s_mount_lock);
    for (int i = ESPIX_FS_FD_BASE; i < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX; i++) {
        if (s_fds[i].lower_fd < 0) {
            s_fds[i].lower_fd = lower_fd;
            s_fds[i].mount    = (uint8_t)((mount - s_mounts) + 1);
            s_fds[i].owner    = owner;
            s_fds[i].refs     = 1;
            s_fds[i].path     = path;
            s_fds[i].unsynced = false;
            s_fds[i].flags    = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
            fd = i;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return fd;
}

/*
 * Forget which layer the number belonged to. IDF releases its own entry around
 * the call, and there is deliberately nothing else to do here: this runs inside
 * a VFS op, under whatever locks the caller already holds, and taking a lock
 * from there is what the unregister call that used to live here got wrong --
 * lwIP holds a spinlock while it closes a socket, and a mutex taken from under
 * it asserts.
 */
static void fd_slot_free(int fd)
{
    if (!fd_ours(fd)) {
        return;
    }

    portENTER_CRITICAL(&s_mount_lock);
    s_fds[fd].lower_fd = -1;
    s_fds[fd].mount    = 0;
    s_fds[fd].owner    = ESPIX_PID_NONE;
    s_fds[fd].refs     = 0;
    portEXIT_CRITICAL(&s_mount_lock);
}

/*
 * Take one reference off a key.
 *
 * Returns 1 when this was the last one -- the caller then owns the real close
 * and must release the slot -- 0 when another descriptor still holds the file,
 * and -1 when the number is not one of espix's keys at all.
 */
static int fd_slot_unref(int fd, fd_slot_t *out)
{
    if (!fd_ours(fd)) {
        return -1;
    }

    int rc = -1;

    portENTER_CRITICAL(&s_mount_lock);
    if (s_fds[fd].lower_fd >= 0) {
        *out = s_fds[fd];
        if (s_fds[fd].refs > 1) {
            s_fds[fd].refs--;
            rc = 0;
        } else {
            rc = 1;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return rc;
}

/*
 * Close everything a process left open.
 *
 * By finding IDF's descriptor for each of espix's keys and closing through
 * IDF -- *not* by calling the layer below directly, which is what leaked.
 *
 * The descriptor the app holds is IDF's: esp_vfs_open() calls this VFS's open
 * first (which returns espix's key) and only then allocates an entry from its
 * own table, storing the key as that entry's local_fd. So espix is never told
 * the number the app used, and only esp_vfs_close() releases the entry.
 * Calling close_p directly, as this used to, freed espix's slot and the
 * filesystem's handle and left IDF's entry allocated for the rest of the boot
 * -- and the pool is MAX_FDS (== FD_SETSIZE, shared with sockets), so a few
 * killed apps exhausted it and then nothing could open a file at all.
 *
 * The descriptor is looked up rather than remembered because there is nowhere
 * to remember it: the key is all espix is given, and IDF allocates after the
 * call returns. get_local_fd() is IDF's own lookup, and the scan runs over
 * MAX_FDS entries once per dead process.
 */
void espix_fs_fds_close_owned(int32_t pid)
{
    if (pid < 0) {
        return;
    }

    for (int key = ESPIX_FS_FD_BASE; key < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX; key++) {
        bool mine;

        portENTER_CRITICAL(&s_mount_lock);
        mine = (s_fds[key].lower_fd >= 0 && s_fds[key].owner == pid);
        portEXIT_CRITICAL(&s_mount_lock);

        if (!mine) {
            continue;
        }

        /*
         * Every descriptor, not just the first: dup()/dup2() leave more than
         * one IDF entry pointing at a key, and all of them must be released
         * for the pool to come back. vfs_close() refcounts the key, so the
         * layer below is still closed exactly once.
         */
        for (int fd = 0; fd < MAX_FDS; fd++) {
            if (get_local_fd(get_vfs_for_fd(fd), fd) == key) {
                (void)close(fd);
            }
        }
    }
}

/* The file behind fd is no single process's: the sweep at a process's end leaves it to its holders. */
void espix_fs_fd_disown(int fd)
{
    const int key = get_local_fd(get_vfs_for_fd(fd), fd);
    if (!fd_ours(key)) {
        return;
    }
    portENTER_CRITICAL(&s_mount_lock);
    if (s_fds[key].lower_fd >= 0) {
        s_fds[key].owner = ESPIX_PID_NONE;
    }
    portEXIT_CRITICAL(&s_mount_lock);
}

/* ------------------------------------------------------------------ */
/* dup(), dup2() and the F_DUPFD family                                 */
/* ------------------------------------------------------------------ */

/*
 * Take a second reference to a key and install a descriptor for it, at the
 * lowest free number that is at least `min`.
 *
 * IDF's register_fd() only ever hands out the lowest free number, so a floor
 * is reached by briefly holding every free number below it -- placeholders
 * registered and then released -- which forces the next allocation above the
 * floor. The placeholders carry no key and are never handed to anyone, and
 * unregister_fd() releases them without calling into the VFS, so they cannot
 * close anything.
 *
 * The window is small but real: another task allocating a descriptor while the
 * placeholders are held can take the number we wanted, and the caller then
 * sees a larger one (dup2() fails; F_DUPFD is still within its contract). That
 * is a race IDF's API does not let espix close, and it is written down rather
 * than papered over.
 */
/* A number dup can share: one of espix's keys, or an open device's slot. */
static bool dup_shareable(int key)
{
    return fd_ours(key) || espix_synth_fd(key);
}

static bool dup_ref(int key)
{
    if (espix_synth_fd(key)) {
        return espix_synth_ref(key) == 0;
    }
    portENTER_CRITICAL(&s_mount_lock);
    const bool live = (s_fds[key].lower_fd >= 0);
    if (live) {
        s_fds[key].refs++;
    }
    portEXIT_CRITICAL(&s_mount_lock);
    if (!live) {
        errno = EBADF;
    }
    return live;
}

static void dup_unref(int key)
{
    if (espix_synth_fd(key)) {
        (void)espix_synth_close(key);
        return;
    }
    portENTER_CRITICAL(&s_mount_lock);
    s_fds[key].refs--;
    portEXIT_CRITICAL(&s_mount_lock);
}

static int dup_place(int vfs_index, int key, int min)
{
    if (!dup_ref(key)) {
        return -1;
    }

    uint8_t ph[MAX_FDS];
    _Static_assert(MAX_FDS <= 256, "a descriptor fits a byte");
    int nph = 0;

    for (int i = 0; i < MAX_FDS; i++) {
        const int fd = register_fd(vfs_index, 0, false);
        if (fd < 0) {
            break;                          /* the table is full */
        }
        if (fd >= min) {
            unregister_fd(fd);              /* this is the one we want next */
            break;
        }
        ph[nph++] = (uint8_t)fd;                     /* a free number below the floor */
    }

    const int nfd = register_fd(vfs_index, key, false);

    for (int i = 0; i < nph; i++) {
        unregister_fd(ph[i]);
    }

    if (nfd < 0) {
        dup_unref(key);
        errno = EMFILE;
    }
    return nfd;
}

/*
 * dup(2). The number the app holds is IDF's; the open file is espix's key, or
 * a device's slot. A duplicate is a second IDF entry carrying the *same*
 * number, which is what makes the two share an offset, and a reference count is
 * what stops the first close from closing the file under the second.
 *
 * A socket or another VFS's descriptor has no espix slot to reference, so it is
 * refused with EBADF rather than half-done. Returns the new descriptor, or -1
 * with errno set.
 */
int espix_fs_dup_fd(int fd)
{
    const void *const             vfs = get_vfs_for_fd(fd);
    const espix_fd_entry_t *const e   = get_fd_entry(fd);
    const int                     key = get_local_fd(vfs, fd);

    if (e == NULL || e->vfs_index < 0 || !dup_shareable(key)) {
        errno = EBADF;
        return -1;
    }
    return dup_place(e->vfs_index, key, 0);
}

/* fcntl(fd, F_DUPFD, n): dup(2) with a floor on the number. */
int espix_fs_dup_min_fd(int fd, int min)
{
    const void *const             vfs = get_vfs_for_fd(fd);
    const espix_fd_entry_t *const e   = get_fd_entry(fd);
    const int                     key = get_local_fd(vfs, fd);

    if (e == NULL || e->vfs_index < 0 || !dup_shareable(key)) {
        errno = EBADF;
        return -1;
    }
    if (min < 0 || min >= MAX_FDS) {
        errno = EINVAL;
        return -1;
    }
    return dup_place(e->vfs_index, key, min);
}

/*
 * dup2(2): the same, but landing on a *named* number after closing what the
 * caller had there.
 *
 * A number above newfd would satisfy the floor but not the call, so it is given
 * back and reported EMFILE -- the only honest answer when the exact number was
 * taken from under us.
 */
int espix_fs_dup2_fd(int oldfd, int newfd)
{
    const void *const             vfs = get_vfs_for_fd(oldfd);
    const espix_fd_entry_t *const e   = get_fd_entry(oldfd);
    const int                     key = get_local_fd(vfs, oldfd);

    if (e == NULL || e->vfs_index < 0 || !dup_shareable(key) ||
        newfd < 0 || newfd >= MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    if (oldfd == newfd) {
        return newfd;
    }

    /*
     * POSIX closes the target first; the duplicate then takes its number. In a
     * table of its own the target is always the caller's, and here the table is
     * the system's: only a file the caller opened is closed. A number anyone
     * else holds -- another process's file, a socket, a terminal, the console's
     * 0-2 -- is busy rather than closed under them.
     */
    const espix_fd_entry_t *const t = get_fd_entry(newfd);
    if (get_vfs_for_fd(newfd) != NULL) {
        const int         tkey = get_local_fd(get_vfs_for_fd(newfd), newfd);
        const espix_pid_t self = espix_proc_self_pid();
        bool              mine = false;
        if (t != NULL && t->vfs_index == e->vfs_index && fd_ours(tkey) && self != ESPIX_PID_NONE) {
            portENTER_CRITICAL(&s_mount_lock);
            mine = s_fds[tkey].lower_fd >= 0 && s_fds[tkey].owner == self;
            portEXIT_CRITICAL(&s_mount_lock);
        }
        if (!mine) {
            errno = EBUSY;
            return -1;
        }
        (void)close(newfd);
    }

    const int nfd = dup_place(e->vfs_index, key, newfd);
    if (nfd < 0) {
        return -1;
    }
    if (nfd != newfd) {
        (void)close(nfd);
        errno = EMFILE;
        return -1;
    }
    return nfd;
}

static const lower_t *mount_by_dir(DIR *pdir)
{
    const lower_t *l = NULL;

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir && s_dir_map[i].mount != 0) {
            l = &s_mounts[s_dir_map[i].mount - 1];
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return l;
}

static void dir_map_set(DIR *pdir, const lower_t *mount)
{
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir || s_dir_map[i].mount == 0) {
            s_dir_map[i].dirp  = pdir;
            s_dir_map[i].mount = (uint8_t)((mount - s_mounts) + 1);
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
}

static void dir_map_clear(DIR *pdir)
{
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir) {
            s_dir_map[i].dirp  = NULL;
            s_dir_map[i].mount = 0;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
}

/* Refuse rather than crash when the layer below does not implement something. */
#define NO_LOWER(expr) ((expr) == NULL)

/* A call into the filesystem below: a kill waits for it to return. */
#define LOWER(call) ({ espix_proc_fs_enter(); __typeof__(call) r__ = (call); \
                       espix_proc_fs_leave(); r__; })

/* No such operation below; a pulled device's volume fails with EIO, as Linux's does. */
static int nolower(const lower_t *l)
{
    errno = l->dead ? EIO : ENOSYS;
    return -1;
}

/* An fd this VFS never handed out: not a device, and not on any mount. */
static int ebadf(void)
{
    errno = EBADF;
    return -1;
}

static bool refuse_ro(const lower_t *l)
{
    if (l->read_only) {
        errno = EROFS;
        return true;
    }
    return false;
}

/*
 * Resolve a path the caller gave us against the caller's working directory,
 * and refuse it if the caller's process may not name it.
 *
 * This is what gives a loaded app a working directory, and it only works
 * because espix owns this VFS. ESP-IDF has none to offer -- its chdir() is a
 * hardcoded ENOSYS stub and its getcwd() always answers "/" -- but a VFS
 * registered at "" matches *any* path in get_vfs_for_path(), relative ones
 * included, and translate_path() hands it over verbatim. So "data.txt" arrives
 * here and espix resolves it itself; IDF's stubs never come into it.
 *
 * espix_fs_resolve() is the same normalisation every shell command goes
 * through, so `cd ..` from the shell and chdir("..") from an app agree about
 * what they mean.
 *
 * An absolute path still needs normalising, not just passing along: an app is
 * free to open "/etc/../etc/hostname", and the mode attribute is keyed by
 * path, so two spellings of one file must not become two entries.
 *
 * Which is also what makes the root test below sound. `..` is resolved by
 * popping segments *before* anything compares prefixes, so "/srv/www/../../etc"
 * is already "/etc" when it is asked about -- a confined process cannot climb
 * out by spelling its way there, and there is no second syntax to get wrong.
 *
 * Sets errno itself, because it now has two reasons to fail.
 */
static const char *resolve(const char *path, char *buf, size_t len)
{
    if (path == NULL) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    /*
     * One lookup for both, because this runs on every path operation in the
     * system and espix_proc_cwd() and espix_proc_root() would each walk the
     * process table to answer half of it. For the commonest callers -- an SSH
     * session task, SFTP, the console, anything of espix's own -- that walk
     * finds nothing and returns the default, so paying for it twice is pure
     * waste on the hottest path there is.
     */
    const char *cwd  = "/";
    const char *root = "";
    espix_proc_paths(&cwd, &root);

    if (espix_fs_resolve(cwd, path, buf, len) != ESP_OK) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    /*
     * ENOENT rather than EACCES on purpose. "Permission denied" confirms the
     * path exists, and a confined process probing one path at a time would map
     * the filesystem it is supposed to be unable to see.
     *
     * espix_fs_root_permits() is asked rather than `root` compared here, so
     * that this and espix_fs_admin_check() cannot drift apart about what a root
     * means -- including the exemption for a raised task.
     */
    if (root[0] != '\0' && !espix_fs_root_permits(buf)) {
        errno = ENOENT;
        return NULL;
    }
    return buf;
}

/* The path ops all start the same way; this keeps that from being eleven
 * copies of five lines. resolve() has set errno. */
#define RESOLVE_OR_FAIL(path, fail)                                           \
    char        resolved__[ESPIX_PATH_MAX];                                   \
    const char *p = resolve((path), resolved__, sizeof(resolved__));          \
    if (p == NULL) {                                                          \
        return (fail);                                                        \
    }

/* ------------------------------------------------------------------ */
/* File operations                                                     */
/* ------------------------------------------------------------------ */

/* Every change the VFS makes to a name or a file's contents, counted (espix_fs_changes()). */
static uint32_t s_changes;

static void changed(void)
{
    __atomic_add_fetch(&s_changes, 1, __ATOMIC_RELAXED);
}

uint32_t espix_fs_changes(void)
{
    return __atomic_load_n(&s_changes, __ATOMIC_RELAXED);
}

static uint32_t path_hash(const char *p)
{
    uint32_t h = 2166136261u;       /* FNV-1a */
    while (*p != '\0') {
        h = (h ^ (uint8_t)*p++) * 16777619u;
    }
    return h;
}

/*
 * LittleFS and FAT show a file's new data and size to others only once its writer syncs, where Linux
 * shows them at once: sync p's writers before it is opened or stat'ed. ext's files share one cache.
 */
static void sync_writers(const lower_t *l, uint32_t path)
{
    if (l->meta != NULL || NO_LOWER(l->ops->fsync_p)) {
        return;
    }
    for (int key = ESPIX_FS_FD_BASE; key < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX; key++) {
        if (s_fds[key].path != path || !s_fds[key].unsynced) {
            continue;
        }
        int lower_fd = -1;
        portENTER_CRITICAL(&s_mount_lock);
        if (s_fds[key].path == path && s_fds[key].unsynced && s_fds[key].mount == (uint8_t)((l - s_mounts) + 1)) {
            lower_fd = s_fds[key].lower_fd;
            s_fds[key].unsynced = false;
        }
        portEXIT_CRITICAL(&s_mount_lock);
        if (lower_fd >= 0) {
            (void)LOWER(l->ops->fsync_p(l->ctx, lower_fd));
        }
    }
}

/* n is what a change to key's file returned. */
static ssize_t wrote(int key, ssize_t n)
{
    if (n >= 0) {
        __atomic_store_n(&s_fds[key].unsynced, true, __ATOMIC_RELEASE);
    }
    return n;
}

static int vfs_open(void *ctx, const char *path, int flags, int mode)
{
    RESOLVE_OR_FAIL(path, -1);

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_OPEN, flags);
    if (err != 0) {
        errno = err;
        return -1;
    }
    /*
     * Devices are answered here -- after the access check above, never before.
     * That ordering is the reason the table lives inside this VFS at all: a
     * filesystem registered at "/dev" would be reached without the check, which
     * is precisely what fs.c warns about.
     */
    const void *dev = espix_synth_lookup(p);
    if (dev != NULL) {
        return espix_synth_open(dev, flags);
    }
    if (espix_synth_isdir(p)) {
        errno = EISDIR;
        return -1;
    }
    if (espix_synth_under(p)) {
        /*
         * The subtree is espix's and answers to the table alone, so a name
         * that is not a node does not exist -- and no create can land on a
         * synthetic directory. Both branches keep /dev out of littlefs
         * entirely, which is what hides whatever an older image left there.
         */
        errno = (flags & O_CREAT) ? EROFS : ENOENT;
        return -1;
    }

    /*
     * Chosen after the two /dev branches above rather than before: /dev is
     * answered without reaching a filesystem at all, so no mount is needed
     * until this point.
     */
    const lower_t *l = mount_by_path(p);

    if (NO_LOWER(l->ops->open_p)) {
        return nolower(l);
    }

    /*
     * Whether this call is the one that brings the file into existence has to
     * be decided before the open, not after: O_CREAT on a file that is already
     * there must not re-stamp an owner.
     */
    struct stat before;
    const bool  creating = (flags & O_CREAT) && stat(p, &before) != 0;

    /* As Linux: an existing file opens read-only on a read-only mount. */
    if (((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC) || creating) &&
        refuse_ro(l)) {
        return -1;
    }

    const uint32_t hash = path_hash(p);
    sync_writers(l, hash);
    const int fd = LOWER(l->ops->open_p(l->ctx, p, flags, mode));

    /*
     * The device fd reservation, enforced rather than assumed. esp_vfs stores a
     * local fd in a uint8_t, so devices take the top of that range; if the
     * filesystem ever hands out an fd that far up, the two would alias and a
     * read of somebody's file would come back as firmware. Refuse instead.
     * littlefs indexes a cache that starts at a few entries and FD_SETSIZE here
     * is MEMP_NUM_NETCONN, so this is unreachable in practice -- which is why
     * it is worth a branch rather than a comment promising it cannot happen.
     */
    if (fd >= ESPIX_SYNTH_FD_BASE) {
        if (!NO_LOWER(l->ops->close_p)) {
            LOWER(l->ops->close_p(l->ctx, fd));
        }
        errno = EMFILE;
        return -1;
    }

    if (fd < 0) {
        return fd;                      /* the layer below set errno */
    }

    /*
     * The caller never sees the filesystem's number. It gets one of espix's own,
     * which travels to IDF as the file's `local_fd` -- stored verbatim there and
     * handed back on every call -- so that two filesystems both counting from
     * zero cannot share an entry. See the comment on s_fds.
     */
    const int key = fd_slot_alloc(fd, l, hash, flags);
    if (key < 0) {
        /* Out of keys rather than out of anything the caller can free: hand the
         * lower fd back instead of leaking it. */
        if (!NO_LOWER(l->ops->close_p)) {
            LOWER(l->ops->close_p(l->ctx, fd));
        }
        errno = EMFILE;
        return -1;
    }

    if (creating) {
        espix_fs_claim(p, (mode_t)mode);
    }
    if (flags & (O_CREAT | O_TRUNC)) {
        changed();
    }
    return key;
}

static int vfs_close(void *ctx, int fd)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_close(fd);
    }
    fd_slot_t slot;
    const int unref = fd_slot_unref(fd, &slot);
    if (unref < 0) {
        return ebadf();
    }
    if (unref == 0) {
        /* Another descriptor still holds this open file, so this is not the
         * close of the file. See refs in fd_slot_t. */
        return 0;
    }

    const lower_t *l = mount_of_slot(&slot);
    const int rc = NO_LOWER(l->ops->close_p)
                       ? nolower(l) : LOWER(l->ops->close_p(l->ctx, slot.lower_fd));
    /* Forgotten either way: a failed close still leaves the fd not ours. esp_vfs
     * releases its own entry around this call, so nothing is unregistered. */
    fd_slot_free(fd);
    return rc;
}

static ssize_t vfs_read(void *ctx, int fd, void *dst, size_t size)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_read(fd, dst, size);
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    return NO_LOWER(l->ops->read_p)
               ? nolower(l) : LOWER(l->ops->read_p(l->ctx, slot.lower_fd, dst, size));
}

static ssize_t vfs_write(void *ctx, int fd, const void *data, size_t size)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_write(fd, data, size);
    }
    changed();
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->ops->write_p)
               ? nolower(l) : wrote(fd, LOWER(l->ops->write_p(l->ctx, slot.lower_fd, data, size)));
}

static ssize_t vfs_pread(void *ctx, int fd, void *dst, size_t size, off_t off)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_pread(fd, dst, size, off);
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    return NO_LOWER(l->ops->pread_p)
               ? nolower(l) : LOWER(l->ops->pread_p(l->ctx, slot.lower_fd, dst, size, off));
}

static ssize_t vfs_pwrite(void *ctx, int fd, const void *src, size_t size,
                          off_t off)
{
    if (espix_synth_fd(fd)) {
        /* Only /dev/null accepts writes, and it discards them, so the offset
         * changes nothing. */
        (void)off;
        return espix_synth_write(fd, src, size);
    }
    changed();
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->ops->pwrite_p)
               ? nolower(l)
               : wrote(fd, LOWER(l->ops->pwrite_p(l->ctx, slot.lower_fd, src, size, off)));
}

static off_t vfs_lseek(void *ctx, int fd, off_t size, int mode)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_lseek(fd, size, mode);
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    return NO_LOWER(l->ops->lseek_p)
               ? nolower(l) : LOWER(l->ops->lseek_p(l->ctx, slot.lower_fd, size, mode));
}

/*
 * ESPIX_NOT_POSIX: st_uid and st_gid come back 0 from an fstat(), where vfs_stat()
 * now answers from the ownership rule. The rule is path-based and a descriptor is
 * not a path, so this cannot ask it -- the fix would be to remember the path on the
 * fd slot. Nothing reads these fields yet; docs/ROADMAP.md's surface table has it.
 */
/* st_blocks, in 512-byte units, for a filesystem that leaves it 0: the size in whole 4 KB blocks, which du and ls -s read. */
static void blocks_fill(struct stat *st)
{
    if (st->st_blocks == 0 && st->st_size > 0) {
        st->st_blocks = (blkcnt_t)(((uint64_t)st->st_size + 4095) / 4096 * 8);
    }
}

static int vfs_fstat(void *ctx, int fd, struct stat *st)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_fstat(fd, st);
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    if (NO_LOWER(l->ops->fstat_p)) {
        return nolower(l);
    }
    const int r = LOWER(l->ops->fstat_p(l->ctx, slot.lower_fd, st));

    /*
     * stdio sizes its FILE buffer from st_blksize, and picolibc falls back to
     * 128 bytes when a filesystem reports none -- fatfs is configured with 0,
     * and ext's is 512. Under newlib the fallback was 1 kB, and even that
     * turned every large fread into one read() per kilobyte down here, which
     * capped the filesystems at ~200 kB/s. Report a real block, whatever the
     * lower layer said, so every stdio user reads in sensible units, not just
     * the paths that avoid stdio.
     */
    if (r == 0 && st->st_blksize < 4096) {
        st->st_blksize = 4096;
    }
    if (r == 0) {
        blocks_fill(st);
    }
    return r;
}

void espix_fs_sync_all(void)
{
    for (int key = ESPIX_FS_FD_BASE; key < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX; key++) {
        fd_slot_t slot;
        if (fd_slot_get(key, &slot)) {
            const lower_t *l = mount_of_slot(&slot);
            if (!NO_LOWER(l->ops->fsync_p)) {
                (void)LOWER(l->ops->fsync_p(l->ctx, slot.lower_fd));
            }
        }
    }
#if CONFIG_ESPIX_FS_EXT4
    espix_fs_ext_sync_all();
#endif
}

static int vfs_fsync(void *ctx, int fd)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_fsync(fd);
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    return NO_LOWER(l->ops->fsync_p)
               ? nolower(l) : LOWER(l->ops->fsync_p(l->ctx, slot.lower_fd));
}

static int vfs_fcntl(void *ctx, int fd, int cmd, int arg)
{
    if (espix_synth_fd(fd)) {
        /* Nothing here has flags worth reporting, and F_GETFL returning 0 is
         * more useful to a caller than ENOSYS. */
        (void)cmd; (void)arg;
        return 0;
    }
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    if (cmd == F_GETFL) {
        return slot.flags;
    }
    const lower_t *l = mount_of_slot(&slot);
    /* O_NONBLOCK changes nothing on a file, as on Linux: only O_APPEND is the filesystem's business. */
    const bool below = cmd != F_SETFL || ((arg ^ slot.flags) & O_APPEND) != 0;
    const int  r     = !below ? 0
                     : NO_LOWER(l->ops->fcntl_p) ? nolower(l)
                     : LOWER(l->ops->fcntl_p(l->ctx, slot.lower_fd, cmd, arg));
    if (cmd == F_SETFL && r == 0) {
        s_fds[fd].flags = (slot.flags & O_ACCMODE) | (arg & (O_APPEND | O_NONBLOCK));
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* Directory and path operations                                       */
/* ------------------------------------------------------------------ */

/*
 * Not gated. POSIX does not require read permission to stat a file -- it
 * requires execute on each parent directory, which is a path traversal check
 * espix does not do. Gating it would be stricter than Unix rather than closer
 * to it, and `ls -l` would start failing on directories you can list.
 */
/*
 * ...and this is where stat() starts telling the truth about a mode.
 *
 * LittleFS stores no permission bits, so the port fills in S_IFREG or S_IFDIR
 * and stops. espix knows better -- espix_fs_mode() answers from the file's
 * attribute or from the rule -- and this is the one place every caller passes
 * through, so it belongs here rather than in each of them.
 *
 * It replaces three separate lookups. `ls -l`, the SFTP server and the exec
 * path each
 * called espix_fs_mode() alongside stat() because stat() could not be trusted;
 * now they read st_mode like any other program would, and an app that calls
 * stat() sees exactly what `ls -l` shows without espix wrapping anything.
 *
 * espix_fs_mode() may open the file to sniff the ELF magic, which re-enters
 * this VFS through open(). Safe, and not by luck: esp_vfs_open() holds no lock
 * while calling a filesystem op, and nothing here is holding one either. It
 * cannot recurse back into stat().
 */
static int vfs_stat(void *ctx, const char *path, struct stat *st)
{
    RESOLVE_OR_FAIL(path, -1);

    if (espix_synth_stat_path(p, st)) {
        return 0;
    }

    const void *dev = espix_synth_lookup(p);
    if (dev != NULL) {
        espix_synth_stat(dev, st);
        return 0;
    }
    if (espix_synth_isdir(p)) {
        espix_synth_dir_stat(st);
        return 0;
    }
    if (espix_synth_under(p)) {
        /* A name in /dev that is not a node is not there -- never littlefs. */
        errno = ENOENT;
        return -1;
    }

    const lower_t *l = mount_by_path(p);

    if (NO_LOWER(l->dir->stat_p)) {
        return nolower(l);
    }

    sync_writers(l, path_hash(p));
    const int rc = LOWER(l->dir->stat_p(l->ctx, p, st));
    if (rc == 0) {
        /*
         * Replaced, not or-ed. The filesystem below reports the type -- S_IFDIR,
         * S_IFREG -- and espix decides the permissions, which is the split Linux
         * draws between its VFS and the filesystems under it. FatFs fills in 0777
         * of its own, so or-ing espix's bits into them left every file on a
         * mounted stick world-writable and executable, while the access check
         * computed 0644 from the very same rule: what stat() reported and what
         * espix enforced disagreed.
         */
        mode_t   mode = 0;
        uint16_t uid  = 0;
        uint16_t gid  = 0;
        /* An undecidable mode fails the stat, as Linux's ENOMEM does, rather than guessing 0644. */
        const int merr = espix_fs_mode_owner(p, st, &mode, &uid, &gid);
        if (merr < 0) {
            errno = -merr;
            return -1;
        }
        st->st_mode = (st->st_mode & ~(mode_t)ESPIX_MODE_BITS) | (mode & ESPIX_MODE_BITS);

        /*
         * And the owner, from the same rule the mode came from. Nothing ever
         * filled these two fields, so every file in espix reported uid 0 -- while
         * `ls -l` reported the real owner, because it asks espix_fs_owner(). Two
         * different sources for one fact, and nothing said so: a caller reading
         * ownership POSIX-style was told root, and an app that chowned something
         * to the uid it read would have chowned it to root.
         *
         * A device node is not this path: espix_synth_stat() above leaves them at 0,
         * which is right, because a device is the kernel's.
         */
        st->st_uid = uid;
        st->st_gid = gid;
        blocks_fill(st);
    }
    return rc;
}

static int vfs_unlink(void *ctx, const char *path)
{
    RESOLVE_OR_FAIL(path, -1);
    changed();

    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        /* Nothing in /dev is a name espix will edit. */
        errno = EROFS;
        return -1;
    }

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_UNLINK, 0);
    if (err != 0) {
        errno = err;
        return -1;
    }
    const lower_t *l = mount_by_path(p);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->dir->unlink_p) ? nolower(l)
                                      : LOWER(l->dir->unlink_p(l->ctx, p));
}

/*
 * POSIX's rename replaces what is at dst, which ext and FAT refuse with EEXIST: a file by a file, an
 * empty directory by a directory. The same file under both names is left alone, as POSIX says; on FAT,
 * which has no inode numbers, two names equal but for case may be one file, so that stays refused.
 */
static int rename_over(const lower_t *l, const char *src, const char *dst)
{
    struct stat ss, ds;
    if (NO_LOWER(l->dir->stat_p) || LOWER(l->dir->stat_p(l->ctx, src, &ss)) != 0 ||
        LOWER(l->dir->stat_p(l->ctx, dst, &ds)) != 0) {
        errno = EEXIST;
        return -1;
    }
    if (ss.st_ino != 0 && ss.st_ino == ds.st_ino) {
        return 0;
    }
    if (ss.st_ino == 0 && strcasecmp(src, dst) == 0) {
        errno = EEXIST;
        return -1;
    }
    if (S_ISDIR(ss.st_mode) != S_ISDIR(ds.st_mode)) {
        errno = S_ISDIR(ds.st_mode) ? EISDIR : ENOTDIR;
        return -1;
    }
    int (*const drop)(void *, const char *) = S_ISDIR(ds.st_mode) ? l->dir->rmdir_p : l->dir->unlink_p;
    if (NO_LOWER(drop) || LOWER(drop(l->ctx, dst)) != 0) {
        return -1;
    }
    return LOWER(l->dir->rename_p(l->ctx, src, dst));
}

static int vfs_rename(void *ctx, const char *src, const char *dst)
{
    changed();
    char abs_src[ESPIX_PATH_MAX];
    char abs_dst[ESPIX_PATH_MAX];

    /* No errno of its own: resolve() has set the right one, and overwriting it
     * here would report a path outside the root as merely too long. */
    if (resolve(src, abs_src, sizeof(abs_src)) == NULL ||
        resolve(dst, abs_dst, sizeof(abs_dst)) == NULL) {
        return -1;
    }

    /* A rename edits two names; either one landing in /dev is refused, in
     * both directions, because nothing there is a littlefs name. */
    if (espix_synth_isdir(abs_src) || espix_synth_under(abs_src) ||
        espix_synth_isdir(abs_dst) || espix_synth_under(abs_dst)) {
        errno = EROFS;
        return -1;
    }

    /* Both ends: a rename removes a name here and creates one there. */
    int err = espix_fs_access_check(abs_src, ESPIX_FS_ACCESS_RENAME, 0);
    if (err == 0) {
        err = espix_fs_access_check(abs_dst, ESPIX_FS_ACCESS_RENAME, 0);
    }
    if (err != 0) {
        errno = err;
        return -1;
    }
    /*
     * One filesystem for both names: moving data between two mounts is not a
     * rename, and EXDEV is what every Unix says about it rather than
     * half-doing it.
     */
    const lower_t *l = mount_by_path(abs_src);
    if (mount_by_path(abs_dst) != l) {
        errno = EXDEV;
        return -1;
    }
    if (refuse_ro(l)) {
        return -1;
    }

    if (NO_LOWER(l->dir->rename_p)) {
        return nolower(l);
    }
    const int r = LOWER(l->dir->rename_p(l->ctx, abs_src, abs_dst));
    return (r != 0 && errno == EEXIST) ? rename_over(l, abs_src, abs_dst) : r;
}

static DIR *vfs_opendir(void *ctx, const char *name)
{
    RESOLVE_OR_FAIL(name, NULL);

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_OPENDIR, 0);
    if (err != 0) {
        errno = err;
        return NULL;
    }
    if (espix_synth_isdir(p)) {
        return espix_synth_opendir(p);
    }
    if (espix_synth_under(p)) {
        /* Only /dev itself is a directory here. */
        errno = ENOTDIR;
        return NULL;
    }
    const lower_t *l = mount_by_path(p);

    if (NO_LOWER(l->dir->opendir_p)) {
        errno = ENOSYS;
        return NULL;
    }

    /*
     * readdir and closedir get this handle and no path, so the mount it came
     * from is remembered here and looked up again on those calls.
     */
    DIR *pdir = LOWER(l->dir->opendir_p(l->ctx, p));
    if (pdir != NULL) {
        dir_map_set(pdir, l);
    }
    return pdir;
}

static struct dirent *vfs_readdir(void *ctx, DIR *pdir)
{
    if (espix_synth_dirp(pdir)) {
        return espix_synth_readdir(pdir);
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l == NULL) {
        errno = EBADF;
        return NULL;
    }
    if (NO_LOWER(l->dir->readdir_p)) {
        errno = ENOSYS;
        return NULL;
    }
    return LOWER(l->dir->readdir_p(l->ctx, pdir));
}

static int vfs_readdir_r(void *ctx, DIR *pdir, struct dirent *entry,
                         struct dirent **out)
{
    if (espix_synth_dirp(pdir)) {
        return espix_synth_readdir_r(pdir, entry, out);
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l == NULL) {
        return ebadf();
    }
    return NO_LOWER(l->dir->readdir_r_p)
               ? nolower(l) : LOWER(l->dir->readdir_r_p(l->ctx, pdir, entry, out));
}

static long vfs_telldir(void *ctx, DIR *pdir)
{
    if (espix_synth_dirp(pdir)) {
        return espix_synth_telldir(pdir);
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l == NULL) {
        return -1;
    }
    return NO_LOWER(l->dir->telldir_p) ? nolower(l)
                                       : LOWER(l->dir->telldir_p(l->ctx, pdir));
}

static void vfs_seekdir(void *ctx, DIR *pdir, long offset)
{
    if (espix_synth_dirp(pdir)) {
        espix_synth_seekdir(pdir, offset);
        return;
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l != NULL && !NO_LOWER(l->dir->seekdir_p)) {
        espix_proc_fs_enter();
        l->dir->seekdir_p(l->ctx, pdir, offset);
        espix_proc_fs_leave();
    }
}

static int vfs_closedir(void *ctx, DIR *pdir)
{
    if (espix_synth_dirp(pdir)) {
        return espix_synth_closedir(pdir);
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l == NULL) {
        return ebadf();
    }
    const int rc = NO_LOWER(l->dir->closedir_p) ? nolower(l)
                                                : LOWER(l->dir->closedir_p(l->ctx, pdir));
    dir_map_clear(pdir);
    return rc;
}

static int vfs_mkdir(void *ctx, const char *name, mode_t mode)
{
    RESOLVE_OR_FAIL(name, -1);
    changed();

    /*
     * A synthetic tree's mount point (/dev, /proc) is a real littlefs
     * directory -- created by the engine at init, and the thing that keeps the
     * root listing showing it -- so mkdir of the mount point itself is let
     * through. A name *inside* a tree is not: the tree owns that space and
     * holds no creatable entries.
     */
    if (espix_synth_under(p)) {
        errno = EROFS;
        return -1;
    }

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_MKDIR, 0);
    const lower_t *l = mount_by_path(p);
    if (err != 0 || refuse_ro(l)) {
        /* A name that is taken says so first, as on Linux: mkdir -p relies on it. */
        const int why = (err != 0) ? err : errno;
        struct stat st;
        errno = (vfs_stat(ctx, p, &st) == 0) ? EEXIST : why;
        return -1;
    }
    if (NO_LOWER(l->dir->mkdir_p)) {
        return nolower(l);
    }

    const int rc = LOWER(l->dir->mkdir_p(l->ctx, p, mode));
    if (rc == 0) {
        espix_fs_claim(p, mode);
    }
    return rc;
}

static int vfs_rmdir(void *ctx, const char *name)
{
    RESOLVE_OR_FAIL(name, -1);
    changed();

    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        /* The mount point stays, and nothing inside it is a real directory. */
        errno = EROFS;
        return -1;
    }

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_RMDIR, 0);
    if (err != 0) {
        errno = err;
        return -1;
    }
    const lower_t *l = mount_by_path(p);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->dir->rmdir_p) ? nolower(l) : LOWER(l->dir->rmdir_p(l->ctx, p));
}

static int vfs_truncate(void *ctx, const char *path, off_t length)
{
    RESOLVE_OR_FAIL(path, -1);
    changed();

    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        errno = EROFS;
        return -1;
    }

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_TRUNCATE, 0);
    if (err != 0) {
        errno = err;
        return -1;
    }
    const lower_t *l = mount_by_path(p);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->dir->truncate_p)
               ? nolower(l) : LOWER(l->dir->truncate_p(l->ctx, p, length));
}

static int vfs_ftruncate(void *ctx, int fd, off_t length)
{
    if (espix_synth_fd(fd)) {
        /* /dev/null is already empty and /dev/factory is read-only. */
        (void)length;
        errno = EINVAL;
        return -1;
    }
    changed();
    fd_slot_t slot;
    if (!fd_slot_get(fd, &slot)) {
        return ebadf();
    }
    const lower_t *l = mount_of_slot(&slot);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->dir->ftruncate_p)
               ? nolower(l) : (int)wrote(fd, LOWER(l->dir->ftruncate_p(l->ctx, slot.lower_fd, length)));
}

static int vfs_utime(void *ctx, const char *path, const struct utimbuf *times)
{
    RESOLVE_OR_FAIL(path, -1);
    changed();

    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        errno = EROFS;
        return -1;
    }
    const lower_t *l = mount_by_path(p);
    if (refuse_ro(l)) {
        return -1;
    }
    return NO_LOWER(l->dir->utime_p) ? nolower(l)
                                     : LOWER(l->dir->utime_p(l->ctx, p, times));
}

/* ------------------------------------------------------------------ */
/* The tables                                                          */
/* ------------------------------------------------------------------ */

/*
 * `link_p` and `access_p` stay NULL, mirroring the port. Symlinks are a
 * documented no (LittleFS has no link type). `access` could now be answered
 * from the mode espix already knows -- but the port never provided it, so
 * anything relying on it failing today (the SFTP server's O_EXCL check, for
 * one) would change behaviour. That is an improvement to make deliberately,
 * not a side effect of moving layers.
 *
 * No termios or select: this is a filesystem, not a device.
 */
static const esp_vfs_dir_ops_t s_espix_vfs_dir = {
    .stat_p      = &vfs_stat,
    .link_p      = NULL,
    .unlink_p    = &vfs_unlink,
    .rename_p    = &vfs_rename,
    .opendir_p   = &vfs_opendir,
    .readdir_p   = &vfs_readdir,
    .readdir_r_p = &vfs_readdir_r,
    .telldir_p   = &vfs_telldir,
    .seekdir_p   = &vfs_seekdir,
    .closedir_p  = &vfs_closedir,
    .mkdir_p     = &vfs_mkdir,
    .rmdir_p     = &vfs_rmdir,
    .access_p    = NULL,
    .truncate_p  = &vfs_truncate,
    .ftruncate_p = &vfs_ftruncate,
    .utime_p     = &vfs_utime,
};

static const esp_vfs_fs_ops_t s_espix_vfs = {
    .write_p  = &vfs_write,
    .lseek_p  = &vfs_lseek,
    .read_p   = &vfs_read,
    .pread_p  = &vfs_pread,
    .pwrite_p = &vfs_pwrite,
    .open_p   = &vfs_open,
    .close_p  = &vfs_close,
    .fstat_p  = &vfs_fstat,
    .fcntl_p  = &vfs_fcntl,
    .fsync_p  = &vfs_fsync,
    .dir      = &s_espix_vfs_dir,
};

/*
 * Fill in slot 0. Kept separate from espix_vfs_add_mount() above it because the
 * root is not a mount like the others: it has no prefix, it is the fallback
 * every path reaches, and it is registered with esp_vfs rather than only with
 * the table below.
 */
esp_err_t espix_vfs_register_root(const esp_vfs_fs_ops_t *lower_ops,
                                  void *lower_ctx)
{
    if (lower_ops == NULL || lower_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (lower_ops->dir == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG,
                   "the filesystem below has no directory operations");
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mount_lock);
    lower_t *root = &s_mounts[0];
    root->ops      = lower_ops;
    root->dir      = lower_ops->dir;
    root->ctx      = lower_ctx;
    root->prefix[0] = '\0';
    root->len      = 0;
    /* littlefs carries espix's own mode and owner attributes. */
    root->metadata = ESPIX_FS_META_ESPIX;
    root->owner_uid = ESPIX_FS_OWNER_RULE;
    root->owner_gid = ESPIX_FS_OWNER_RULE;
    root->used     = true;
    portEXIT_CRITICAL(&s_mount_lock);

    /*
     * "" is the fallback: any path no longer prefix claims. That is what makes
     * this the root, and only one VFS can hold it -- there is no "/" entry to
     * share, since esp_vfs_register_fs() requires a prefix of two characters or
     * more. Device VFSes such as /dev/uart keep working by being longer.
     *
     * STATIC because the tables above are `const` and outlive any call;
     * CONTEXT_PTR because the ops take the lower layer as their first argument.
     * The context is slot 0 and is used for nothing but identity: ops pick their
     * mount by path, fd or directory handle, this VFS serving every mount.
     */
    /* Before either registration, so no fd can arrive before the table can
     * answer. */
    fd_table_init();

    /*
     * Not esp_vfs_register_fs_with_id(), which looks like the way to learn the
     * index dup() needs and is a trap: it registers a *path-less* VFS
     * (path_prefix_len = LEN_PATH_PREFIX_IGNORED), and get_vfs_for_path()
     * skips those entirely, so the root answers no path at all. dup() reads
     * the index from the descriptor's own table entry instead; see
     * espix_fd_entry_t.
     */
    const esp_err_t err = esp_vfs_register_fs(
        "", &s_espix_vfs, ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC,
        &s_mounts[0]);

    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot register the root VFS: %s",
                   esp_err_to_name(err));
        return err;
    }

    /*
     * One registration, and only one. A second, path-less one used to live here
     * so that esp_vfs_register_fd() had a VFS to attach file fds to. File fds do
     * not need it -- the numbers espix hands out travel as `local_fd` instead,
     * which IDF stores verbatim (vfs.c:764) -- and a path-less VFS is skipped by
     * get_vfs_for_path() entirely (vfs.c:840), so it was a second thing to get
     * wrong and no help at all. See the comment on s_fds.
     */
    return err;
}

esp_err_t espix_vfs_add_mount(const char *prefix,
                              const esp_vfs_fs_ops_t *ops, void *ctx,
                              espix_fs_meta_t metadata,
                              const espix_fs_meta_ops_t *meta,
                              uint16_t owner_uid, uint16_t owner_gid)
{
    if (ops == NULL || ctx == NULL || prefix == NULL || ops->dir == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * Absolute, at least one character, no trailing slash: a prefix is matched
     * whole, so "/mnt/" would never match "/mnt" and would quietly mount
     * nothing.
     */
    const size_t len = strlen(prefix);
    if (len < 1 || len >= ESPIX_FS_PREFIX_MAX || prefix[0] != '/' ||
        prefix[len - 1] == '/') {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mount_lock);

    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, prefix) == 0) {
            portEXIT_CRITICAL(&s_mount_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }

    lower_t *slot = NULL;
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (!s_mounts[i].used) {
            slot = &s_mounts[i];
            break;
        }
    }
    if (slot == NULL) {
        portEXIT_CRITICAL(&s_mount_lock);
        espix_klog(ESPIX_KLOG_WARN, TAG, "no free mount: %s", prefix);
        return ESP_ERR_NO_MEM;
    }

    slot->ops      = ops;
    slot->dir      = ops->dir;
    slot->ctx      = ctx;
    strlcpy(slot->prefix, prefix, sizeof(slot->prefix));
    slot->len      = len;
    slot->metadata = metadata;
    slot->meta     = meta;
    slot->owner_uid = owner_uid;
    slot->owner_gid = owner_gid;
    slot->used     = true;

    portEXIT_CRITICAL(&s_mount_lock);

    espix_klog(ESPIX_KLOG_INFO, TAG, "mounted %s", prefix);
    return ESP_OK;
}

esp_err_t espix_vfs_del_mount(const char *prefix)
{
    if (prefix == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mount_lock);

    lower_t *slot = NULL;
    for (size_t i = 1; i < ESPIX_FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, prefix) == 0) {
            slot = &s_mounts[i];
            break;
        }
    }
    if (slot == NULL) {
        portEXIT_CRITICAL(&s_mount_lock);
        return ESP_ERR_NOT_FOUND;
    }

    /*
     * Refused while a file is still open on it. There is no way to revoke a
     * lower filesystem's fd -- it belongs to a task somewhere -- so the mount
     * stays until the caller closes up; pulling the volume out from under a
     * reader is the one outcome worse than a failed umount.
     */
    for (int fd = ESPIX_FS_FD_BASE; fd < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX; fd++) {
        if (s_fds[fd].lower_fd >= 0 &&
            s_fds[fd].mount == (uint8_t)((slot - s_mounts) + 1)) {
            portEXIT_CRITICAL(&s_mount_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].mount == (uint8_t)((slot - s_mounts) + 1)) {
            portEXIT_CRITICAL(&s_mount_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }

    slot->used = false;
    slot->ops  = NULL;
    slot->dir  = NULL;
    slot->ctx  = NULL;
    slot->len  = 0;
    /*
     * And `dead`, which is the one that matters here. A slot is reused by the
     * next mount, so a flag left set from the volume that used to be in it makes
     * a *fresh* mount answer with the sentinel: every open on it fails, and the
     * packing does arithmetic on a pointer that is not in this array.
     */
    slot->dead = false;
    slot->prefix[0] = '\0';

    portEXIT_CRITICAL(&s_mount_lock);

    espix_klog(ESPIX_KLOG_INFO, TAG, "unmounted %s", prefix);
    return ESP_OK;
}

espix_fs_meta_t espix_vfs_metadata(const char *abs_path)
{
    const lower_t *l = mount_by_path(abs_path);

    return (l == NULL) ? ESPIX_FS_META_NONE : l->metadata;
}

const espix_fs_meta_ops_t *espix_vfs_meta_ops(const char *abs_path)
{
    const lower_t *l = mount_by_path(abs_path);

    return (l == NULL) ? NULL : l->meta;
}

void espix_vfs_root_set_absent(const esp_vfs_fs_ops_t *ops, void *ctx)
{
    portENTER_CRITICAL(&s_mount_lock);
    s_mounts[0].ops       = ops;
    s_mounts[0].dir       = ops->dir;
    s_mounts[0].ctx       = ctx;
    s_mounts[0].metadata  = ESPIX_FS_META_NONE;
    s_mounts[0].read_only = true;
    portEXIT_CRITICAL(&s_mount_lock);
}

void espix_vfs_root_set_read_only(bool read_only)
{
    portENTER_CRITICAL(&s_mount_lock);
    s_mounts[0].read_only = read_only;
    portEXIT_CRITICAL(&s_mount_lock);
}

bool espix_vfs_read_only(const char *abs_path)
{
    return mount_by_path(abs_path)->read_only;
}

bool espix_fs_on_rootfs(const char *abs_path)
{
    return abs_path != NULL && abs_path[0] == '/' &&
           mount_by_path(abs_path) == &s_mounts[0];
}

bool espix_vfs_mount_owner(const char *abs_path, uint16_t *uid, uint16_t *gid)
{
    const lower_t *l = mount_by_path(abs_path);

    /* The sentinel means the rule answers -- the rootfs, and anything that keeps
     * ownership in the filesystem itself. */
    if (l == NULL || l->owner_uid == ESPIX_FS_OWNER_RULE) {
        return false;
    }
    if (uid != NULL) {
        *uid = l->owner_uid;
    }
    if (gid != NULL) {
        *gid = l->owner_gid;
    }
    return true;
}
