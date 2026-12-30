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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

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
#include "espix_task.h"

#include "espix_vfs_priv.h"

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
#define MOUNTS (ESPIX_FS_MAX_MOUNTS + 1)     /* and /run */
static lower_t s_mounts[MOUNTS];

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
 * Every operation on it fails with EIO (espix_vfs_nolower()), as on Linux.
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
 * Open files, in Linux's two parts: a node_t for the file and a file_t for each open of it.
 *
 * What IDF stores for a descriptor is the file_t's number, its `local_fd`: a byte, handed back on every
 * call. The range sits below the device numbers (espix_synth_fd()). Nothing is registered with IDF for
 * it: esp_vfs_open() makes the one table entry a descriptor needs, and close() releases it.
 */
#define ESPIX_FS_FD_BASE 128
_Static_assert(ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX <= ESPIX_SYNTH_FD_BASE, "a file's key would be a device's");

/* One open of a file: Linux's struct file. dup() and fork() share it, and so its position. */
typedef struct {
    node_t     *node;       /* NULL with refs 0 = free */
    off_t       pos;
    int         refs;       /* descriptors, and calls under way */
    int         flags;      /* F_GETFL's answer */
    /*
     * The process that opened it, or ESPIX_PID_NONE for the shell's own: what the reaper closes when a
     * killed process never ran its own close().
     */
    espix_pid_t owner;
} file_t;

static EXT_RAM_BSS_ATTR file_t s_files[ESPIX_FS_FD_MAX];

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

/* The open behind one of this VFS's numbers, or NULL for a number that is not one. */
static file_t *file_of(int key)
{
    return (key >= ESPIX_FS_FD_BASE && key < ESPIX_FS_FD_BASE + ESPIX_FS_FD_MAX)
               ? &s_files[key - ESPIX_FS_FD_BASE] : NULL;
}

/* One more reference, or false with EBADF for an open that has ended. */
static bool file_ref(file_t *f)
{
    portENTER_CRITICAL(&s_mount_lock);
    const bool live = f != NULL && f->refs > 0 && f->node != NULL;
    if (live) {
        f->refs++;
    }
    portEXIT_CRITICAL(&s_mount_lock);
    if (!live) {
        errno = EBADF;
    }
    return live;
}

#define ESPIX_FS_DIRS  8
static struct {
    DIR             *dirp;
    espix_bin_dir_t *bin;          /* /bin's, to list the kernel's programs after its files */
    uint8_t          mount;        /* index + 1 */
    uint64_t         hash;         /* of its path, for its entries' numbers */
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
    for (size_t i = 1; i < MOUNTS; i++) {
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
    for (size_t i = 1; i < MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, path) == 0) {
            s_mounts[i].dead = true;
            portEXIT_CRITICAL(&s_mount_lock);
            espix_fs_forget_names();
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
    for (size_t i = 1; i < MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, path) == 0) {
            dead = s_mounts[i].dead;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);

    return dead;
}

const lower_t *espix_vfs_hold(const char *path, bool *dead)
{
    *dead = false;
    for (size_t i = 1; i < MOUNTS; i++) {
        const lower_t *const l = &s_mounts[i];
        if (!l->used || strcmp(l->prefix, path) != 0) {
            continue;
        }
        espix_mount_lock(l);
        if (l->used && !l->dead && strcmp(l->prefix, path) == 0) {
            return l;
        }
        *dead = l->dead;
        espix_mount_leave(l);
    }
    return NULL;
}

void espix_vfs_release(const lower_t *l)
{
    espix_mount_leave(l);
}

esp_err_t espix_fs_mount_info(size_t index, espix_fs_mount_t *out)
{
    esp_err_t found = ESP_ERR_NOT_FOUND;

    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 1; i < MOUNTS && found != ESP_OK; i++) {
        if (s_mounts[i].used && !s_mounts[i].memory && index-- == 0) {
            *out  = s_mounts[i].from;
            found = ESP_OK;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return found;
}

uint32_t espix_fs_mount_flags(const struct stat *st)
{
    uint32_t flags = 0;

    portENTER_CRITICAL(&s_mount_lock);
    if (st->st_dev >= 1 && st->st_dev <= MOUNTS && s_mounts[st->st_dev - 1].used) {
        flags = s_mounts[st->st_dev - 1].from.flags;
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return flags;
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
        const file_t *const f = file_of(key);

        portENTER_CRITICAL(&s_mount_lock);
        const bool mine = f->refs > 0 && f->owner == pid;
        portEXIT_CRITICAL(&s_mount_lock);

        if (!mine) {
            continue;
        }

        /*
         * Every descriptor, not just the first: dup()/dup2() leave more than
         * one IDF entry pointing at a key, and all of them must be released
         * for the pool to come back. The last close ends the open.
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
    file_t *const f = file_of(get_local_fd(get_vfs_for_fd(fd), fd));
    if (f == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mount_lock);
    if (f->refs > 0) {
        f->owner = ESPIX_PID_NONE;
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
    return file_of(key) != NULL || espix_synth_fd(key);
}

static bool dup_ref(int key)
{
    if (espix_synth_fd(key)) {
        return espix_synth_ref(key) == 0;
    }
    return file_ref(file_of(key));
}

static int file_put(file_t *f);

static void dup_unref(int key)
{
    if (espix_synth_fd(key)) {
        (void)espix_synth_close(key);
    } else {
        (void)file_put(file_of(key));
    }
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
        const file_t *const tf = file_of(tkey);
        if (t != NULL && t->vfs_index == e->vfs_index && tf != NULL && self != ESPIX_PID_NONE) {
            portENTER_CRITICAL(&s_mount_lock);
            mine = tf->refs > 0 && tf->owner == self;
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

#define HASH_START 14695981039346656037ull

static uint64_t hash_more(uint64_t h, const char *s, bool fold)
{
    for (; *s != '\0'; s++) {
        h = (h ^ (uint8_t)(fold ? tolower((unsigned char)*s) : *s)) * 1099511628211ull;
    }
    return h;
}

static void dir_map_set(DIR *pdir, const lower_t *mount, espix_bin_dir_t *bin, uint64_t hash)
{
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir || s_dir_map[i].mount == 0) {
            s_dir_map[i].dirp  = pdir;
            s_dir_map[i].mount = mount->id;
            s_dir_map[i].bin   = bin;
            s_dir_map[i].hash  = hash;
            bin = NULL;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    free(bin);
}

static void dir_map_clear(DIR *pdir)
{
    espix_bin_dir_t *bin = NULL;
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir) {
            bin = s_dir_map[i].bin;
            s_dir_map[i].dirp  = NULL;
            s_dir_map[i].mount = 0;
            s_dir_map[i].bin   = NULL;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    free(bin);
}

static uint64_t dir_map_hash(DIR *pdir)
{
    uint64_t hash = 0;
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir) {
            hash = s_dir_map[i].hash;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return hash;
}

/* An open directory's own, so only its reader uses it. */
static espix_bin_dir_t *dir_map_bin(DIR *pdir)
{
    espix_bin_dir_t *bin = NULL;
    portENTER_CRITICAL(&s_mount_lock);
    for (size_t i = 0; i < ESPIX_FS_DIRS; i++) {
        if (s_dir_map[i].dirp == pdir) {
            bin = s_dir_map[i].bin;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    return bin;
}

/* A call into the filesystem below: a kill waits for it to return. */
#define LOWER(call) ({ espix_proc_nokill_enter(); __typeof__(call) r__ = (call); \
                       espix_proc_nokill_leave(); r__; })

/* The kernel's program at p while no file has the name, or NULL. */
static const synth_node_t *bin_showing(const lower_t *l, const char *p)
{
    const synth_node_t *const n = espix_bin_lookup(p);
    struct stat st;
    if (n == NULL) {
        return NULL;
    }
    int why;
    uint32_t gen;
    if (espix_names_get(p, &st, &why, &gen)) {
        return (why != 0 || espix_fs_is_kernel(&st)) ? n : NULL;
    }
    return (l->dir->stat_p != NULL && LOWER(l->dir->stat_p(l->ctx, p, &st)) == 0) ? NULL : n;
}

/* A change to p that failed: the kernel's program there cannot be changed, rather than not being there. */
static int bin_kept(const char *p, int r)
{
    if (r != 0 && errno == ENOENT && espix_bin_lookup(p) != NULL) {
        errno = EROFS;
    }
    return r;
}

/* An fd this VFS never handed out: not a device, and not on any mount. */
static int ebadf(void)
{
    errno = EBADF;
    return -1;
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
 * Links are followed next (links.c): all of them, or all but the last name for a
 * call that makes, removes or renames it. The root test comes after that, so a
 * link does not lead out either.
 *
 * Sets errno itself, because it has several reasons to fail.
 */
typedef enum { FOLLOW, FOLLOW_PARENT, AS_IT_IS } follow_t;

/* `type`: espix_fs_special() of what FOLLOW leads to. */
static const char *resolve_type(const char *path, char *buf, size_t len, follow_t how, mode_t *type)
{
    *type = 0;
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
    if ((how == FOLLOW && !espix_links_follow(buf, len, type)) ||
        (how == FOLLOW_PARENT && !espix_links_follow_parent(buf, len))) {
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
    const int why = espix_fs_search_check(buf);
    if (why != 0) {
        errno = why;
        return NULL;
    }
    return buf;
}

static const char *resolve(const char *path, char *buf, size_t len, follow_t how)
{
    mode_t type;
    return resolve_type(path, buf, len, how, &type);
}

/* The path ops all start the same way; this keeps that from being eleven
 * copies of five lines. resolve() has set errno. */
#define RESOLVE_AS(path, how, fail)                                           \
    char        resolved__[ESPIX_PATH_MAX];                                   \
    const char *p = resolve((path), resolved__, sizeof(resolved__), (how));   \
    if (p == NULL) {                                                          \
        return (fail);                                                        \
    }
#define RESOLVE_OR_FAIL(path, fail)      RESOLVE_AS(path, FOLLOW, fail)
#define RESOLVE_NAME_OR_FAIL(path, fail) RESOLVE_AS(path, FOLLOW_PARENT, fail)

/* ------------------------------------------------------------------ */
/* File operations                                                     */
/* ------------------------------------------------------------------ */

/* Every change the VFS makes to a name or a file's contents, counted (espix_fs_changes()). */
static uint32_t s_changes;

static void changed(void)
{
    __atomic_add_fetch(&s_changes, 1, __ATOMIC_RELAXED);
}

/* As an operation on a name ends, whichever way it leaves. */
static void name_changed(const char *const *path)
{
    changed();
    espix_names_forget(*path);
}
#define CHANGES(path) const char *const changes__ __attribute__((cleanup(name_changed), unused)) = (path)

uint32_t espix_fs_changes(void)
{
    return __atomic_load_n(&s_changes, __ATOMIC_RELAXED);
}

static file_t *file_alloc(int flags)
{
    /* Asked before the lock: the answer walks the process table. */
    const espix_pid_t owner = espix_proc_self_pid();
    file_t *f = NULL;

    portENTER_CRITICAL(&s_mount_lock);
    for (int i = 0; i < ESPIX_FS_FD_MAX && f == NULL; i++) {
        if (s_files[i].refs == 0 && s_files[i].node == NULL) {
            f = &s_files[i];
            f->refs  = 1;
            f->pos   = 0;
            f->flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
            f->owner = owner;
        }
    }
    portEXIT_CRITICAL(&s_mount_lock);
    if (f == NULL) {
        errno = EMFILE;
    }
    return f;
}

/* One reference fewer. The last ends the open, and its result is the close's. */
static int file_put(file_t *f)
{
    portENTER_CRITICAL(&s_mount_lock);
    node_t *const n      = f->node;
    const bool    writer = (f->flags & O_ACCMODE) != O_RDONLY;
    const int     left   = (f->refs > 0) ? --f->refs : -1;
    portEXIT_CRITICAL(&s_mount_lock);
    if (left != 0) {
        return (left < 0) ? ebadf() : 0;
    }

    int r = 0;
    if (n != NULL) {
        const lower_t *const l = &s_mounts[n->mount - 1];
        if (espix_mount_enter(l)) {
            espix_locks_drop(n, f);
            r = espix_node_close(l, n, writer);
            espix_mount_leave(l);
        } else {
            /* The device has gone, and the layer below with it. */
            espix_mount_lock(l);
            espix_node_drop(n);
            espix_mount_leave(l);
            errno = EIO;
            r = -1;
        }
    }
    portENTER_CRITICAL(&s_mount_lock);
    f->node  = NULL;
    f->owner = ESPIX_PID_NONE;
    portEXIT_CRITICAL(&s_mount_lock);
    return r;
}

/* A call on a descriptor: its open, its file, and its mount locked. */
typedef struct {
    file_t        *f;
    node_t        *n;
    const lower_t *l;
} use_t;

/* `no` is the access mode the call cannot use: O_WRONLY for a read, O_RDONLY for a write, -1 for either. */
static bool use_begin(int key, int no, use_t *u)
{
    espix_proc_nokill_enter();
    u->f = file_of(key);
    if (!file_ref(u->f)) {
        espix_proc_nokill_leave();
        return false;
    }
    u->n = u->f->node;
    u->l = &s_mounts[u->n->mount - 1];
    if ((u->f->flags & O_ACCMODE) == no) {
        errno = EBADF;
    } else if (espix_mount_enter(u->l)) {
        if (u->n->lower_fd < 0) {
            errno = EIO;
        } else if (no != O_RDONLY || !espix_vfs_refuse_ro(u->l)) {
            return true;
        }
        espix_mount_leave(u->l);
    }
    const int why = errno;
    (void)file_put(u->f);
    errno = why;
    espix_proc_nokill_leave();
    return false;
}

static void use_end(const use_t *u)
{
    espix_mount_leave(u->l);
    const int why = errno;
    (void)file_put(u->f);
    errno = why;
    espix_proc_nokill_leave();
}

static int vfs_open(void *ctx, const char *path, int flags, int mode)
{
    const bool as_named = (flags & O_NOFOLLOW) || (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
    char   buf[ESPIX_PATH_MAX];
    mode_t type;
    const char *const p = resolve_type(path, buf, sizeof(buf), as_named ? FOLLOW_PARENT : FOLLOW, &type);
    if (p == NULL) {
        return -1;
    }
    if (as_named) {
        type = espix_links_type(p);
    }
    if (type == S_IFLNK || (type != 0 && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))) {
        errno = (flags & O_EXCL) ? EEXIST : ELOOP;
        return -1;
    }

    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_OPEN, flags);
    if (err != 0 || type != 0) {        /* a socket's name; and a pipe is opened where one can wait (espix_fifo_open()) */
        errno = (err != 0) ? err : ENXIO;
        return -1;
    }
    /*
     * Devices are answered here -- after the access check above, never before.
     * That ordering is the reason the table lives inside this VFS at all: a
     * filesystem registered at "/dev" would be reached without the check, which
     * is precisely what fs.c warns about.
     */
    const void *dev = espix_synth_lookup(p);
    if (dev != NULL && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        errno = EEXIST;
        return -1;
    }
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
        return espix_vfs_nolower(l);
    }

    const synth_node_t *const prog = bin_showing(l, p);
    if (prog != NULL) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) {
            errno = EEXIST;
            return -1;
        }
        if ((flags & O_ACCMODE) == O_RDONLY) {
            return espix_synth_open(prog, flags);
        }
        if (!(flags & O_TRUNC)) {
            errno = EROFS;
            return -1;
        }
        /* Written from the start: a file of that name from here on, with the mode of what it replaces. */
        flags |= O_CREAT;
        mode   = prog->mode & ESPIX_MODE_BITS;
    }

    file_t *const f = file_alloc(flags);
    if (f == NULL) {
        return -1;
    }
    bool created = false;
    if (espix_mount_enter(l)) {
        f->node = espix_node_open(l, p, flags, mode, &created);
        espix_mount_leave(l);
    }
    if (flags & (O_CREAT | O_TRUNC)) {
        const int why = errno;
        changed();
        espix_names_forget(p);
        errno = why;
    }
    if (f->node == NULL) {
        const int why = errno;
        (void)file_put(f);
        errno = why;
        return -1;
    }

    if (created) {
        espix_fs_claim(p, (mode_t)mode);
    }
    return ESPIX_FS_FD_BASE + (int)(f - s_files);
}

static int vfs_close(void *ctx, int fd)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_close(fd);
    }
    file_t *const f = file_of(fd);
    return (f == NULL) ? ebadf() : LOWER(file_put(f));
}

static ssize_t vfs_read(void *ctx, int fd, void *dst, size_t size)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_read(fd, dst, size);
    }
    use_t u;
    if (!use_begin(fd, O_WRONLY, &u)) {
        return -1;
    }
    const ssize_t got = espix_node_read(u.l, u.n, dst, size, u.f->pos);
    if (got > 0) {
        u.f->pos += got;
    }
    use_end(&u);
    return got;
}

static ssize_t vfs_write(void *ctx, int fd, const void *data, size_t size)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_write(fd, data, size);
    }
    changed();
    use_t u;
    if (!use_begin(fd, O_RDONLY, &u)) {
        return -1;
    }
    const off_t   at  = (u.f->flags & O_APPEND) ? u.n->size : u.f->pos;
    const ssize_t put = espix_node_write(u.l, u.n, data, size, at);
    if (put > 0) {
        u.f->pos = at + put;
    }
    use_end(&u);
    return put;
}

static ssize_t vfs_pread(void *ctx, int fd, void *dst, size_t size, off_t off)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_pread(fd, dst, size, off);
    }
    use_t u;
    if (off < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!use_begin(fd, O_WRONLY, &u)) {
        return -1;
    }
    const ssize_t got = espix_node_read(u.l, u.n, dst, size, off);
    use_end(&u);
    return got;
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
    use_t u;
    if (off < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!use_begin(fd, O_RDONLY, &u)) {
        return -1;
    }
    /* O_APPEND wins over the offset, as on Linux. */
    const ssize_t put = espix_node_write(u.l, u.n, src, size, (u.f->flags & O_APPEND) ? u.n->size : off);
    use_end(&u);
    return put;
}

static off_t vfs_lseek(void *ctx, int fd, off_t size, int mode)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_lseek(fd, size, mode);
    }
    use_t u;
    if (!use_begin(fd, -1, &u)) {
        return -1;
    }
    const off_t from = (mode == SEEK_SET) ? 0 : (mode == SEEK_CUR) ? u.f->pos : (mode == SEEK_END) ? u.n->size : -1;
    off_t to = -1;
    if (from < 0 || (size < 0 && from + size < 0)) {
        errno = EINVAL;
    } else {
        to = u.f->pos = from + size;
    }
    use_end(&u);
    return to;
}

/* Which file it is, for programs that compare two: on a filesystem without numbers, a hash of its path. */
static void number_fill(const lower_t *l, const char *path, struct stat *st)
{
    st->st_dev = l->id;
    if (espix_fs_ino(st) == 0) {
        espix_fs_set_ino(st, hash_more(HASH_START, path, espix_names_fold(l)));
    }
}

/* What a filesystem below leaves at 0: one link, and st_blocks, in 512-byte units, from the size in whole 4 KB blocks. */
static void stat_fill(const lower_t *l, const char *path, struct stat *st)
{
    number_fill(l, path, st);
    if (st->st_nlink == 0) {
        st->st_nlink = 1;
    }
    if (st->st_blocks == 0 && st->st_size > 0) {
        st->st_blocks = (blkcnt_t)(((uint64_t)st->st_size + 4095) / 4096 * 8);
    }
    /* littlefs's "no time kept": every folder, and the files of the flashed image. */
    if (st->st_mtime == (time_t)-1) {
        st->st_mtime = 0;
    }
}

/*
 * The permissions and the owner, where the filesystem below keeps none: it says what a file is, and espix
 * who may do what with it, which is how Linux splits its VFS from the filesystems under it.
 */
static int mode_fill(const char *path, struct stat *st)
{
    mode_t   mode = 0;
    uint16_t uid  = 0;
    uint16_t gid  = 0;
    /* An undecidable mode fails the stat, as Linux's ENOMEM does, rather than guessing 0644. */
    const int err = espix_fs_mode_owner(path, st, &mode, &uid, &gid);
    if (err < 0) {
        errno = -err;
        return -1;
    }
    const mode_t special = espix_fs_special(mode);
    st->st_mode = (special ? special : (st->st_mode & ~(mode_t)ESPIX_MODE_BITS)) | (mode & ESPIX_MODE_BITS);
    if (S_ISSOCK(st->st_mode) || S_ISFIFO(st->st_mode)) {
        st->st_size = 0;            /* what it holds is espix's */
    }
    st->st_uid  = uid;
    st->st_gid  = gid;
    return 0;
}

static int vfs_fstat(void *ctx, int fd, struct stat *st)
{
    if (espix_synth_fd(fd)) {
        return espix_synth_fstat(fd, st);
    }
    use_t u;
    if (!use_begin(fd, -1, &u)) {
        return -1;
    }
    char path[ESPIX_PATH_MAX];
    strlcpy(path, u.n->path, sizeof(path));
    const bool rules    = u.l->metadata == ESPIX_FS_META_ESPIX;
    const bool unlinked = u.n->unlinked;
    int r = u.l->ops->fstat_p(u.l->ctx, u.n->lower_fd, st);
    st->st_size = u.n->size;
    use_end(&u);
    if (r == 0 && rules) {
        r = mode_fill(path, st);
    }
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
        stat_fill(u.l, path, st);
        st->st_nlink -= unlinked;
    }
    return r;
}

void espix_fs_sync_all(void)
{
    for (size_t m = 0; m < MOUNTS; m++) {
        const lower_t *const l = &s_mounts[m];
        if (!l->used || !espix_mount_enter(l)) {
            continue;
        }
        espix_node_sync_all(l);
        espix_mount_leave(l);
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
    use_t u;
    if (!use_begin(fd, -1, &u)) {
        return -1;
    }
    const int r = espix_node_sync(u.l, u.n);
    use_end(&u);
    return r;
}

static int vfs_fcntl(void *ctx, int fd, int cmd, int arg)
{
    if (espix_synth_fd(fd)) {
        /* Nothing here has flags worth reporting, and F_GETFL returning 0 is
         * more useful to a caller than ENOSYS. */
        (void)cmd; (void)arg;
        return 0;
    }
    use_t u;
    if (!use_begin(fd, -1, &u)) {
        return -1;
    }
    int r;
    if (cmd == F_GETFL) {
        r = u.f->flags;
    } else if (cmd == F_SETFL) {
        /* O_NONBLOCK changes nothing on a file, as on Linux. */
        u.f->flags = (u.f->flags & O_ACCMODE) | (arg & (O_APPEND | O_NONBLOCK));
        r = 0;
    } else {
        r = NO_LOWER(u.l->ops->fcntl_p) ? espix_vfs_nolower(u.l) : u.l->ops->fcntl_p(u.l->ctx, u.n->lower_fd, cmd, arg);
    }
    use_end(&u);
    return r;
}

/* As Linux's fcntl() works a range out. */
static int lock_range(const use_t *u, const espix_fs_lock_t *l, int64_t *start, int64_t *end)
{
    int64_t at = (l->whence == SEEK_CUR) ? u->f->pos : (l->whence == SEEK_END) ? u->n->size : 0;
    if (l->whence != SEEK_SET && l->whence != SEEK_CUR && l->whence != SEEK_END) {
        return -EINVAL;
    }
    if (l->start > INT64_MAX - at) {
        return -EOVERFLOW;
    }
    at += l->start;
    if (at < 0 || (l->len < 0 && at + l->len < 0)) {
        return -EINVAL;
    }
    if (l->len > 0 && l->len - 1 > INT64_MAX - at) {
        return -EOVERFLOW;
    }
    *start = (l->len < 0) ? at + l->len : at;
    *end   = (l->len < 0) ? at - 1 : (l->len == 0) ? INT64_MAX : at + l->len - 1;
    return 0;
}

int espix_fs_lock(int fd, const espix_fs_lock_t *l, bool wait)
{
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    for (;;) {
        use_t   u;
        int64_t start = 0, end = INT64_MAX;
        if (!use_begin(get_local_fd(get_vfs_for_fd(fd), fd), -1, &u)) {
            return -errno;
        }
        const int mode = u.f->flags & O_ACCMODE;
        int r = l->whole ? 0 : lock_range(&u, l, &start, &end);
        if (r == 0 && !l->whole && mode == ((l->type == ESPIX_LOCK_EXCLUSIVE) ? O_RDONLY : O_WRONLY) &&
            l->type != ESPIX_LOCK_NONE) {
            r = -EBADF;
        }
        if (r == 0) {
            r = espix_locks_set(u.n, l, (l->process != NULL) ? l->process : u.f, start, end, wait ? self : NULL);
        }
        use_end(&u);
        if (r != -EAGAIN || !wait) {
            return r;
        }
        if (espix_sigcheck_io()) {
            espix_locks_unwait(self);
            return -EINTR;
        }
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, pdMS_TO_TICKS(1000));
    }
}

int espix_fs_lock_test(int fd, espix_fs_lock_t *l)
{
    use_t   u;
    int64_t start, end;
    if (!use_begin(get_local_fd(get_vfs_for_fd(fd), fd), -1, &u)) {
        return -errno;
    }
    const int r = lock_range(&u, l, &start, &end);
    if (r == 0) {
        espix_locks_test(u.n, l, (l->process != NULL) ? l->process : u.f, start, end);
    }
    use_end(&u);
    return r;
}

void espix_fs_lock_gone(int fd, const void *process)
{
    use_t u;
    if (espix_locks_count() > 0 && use_begin(get_local_fd(get_vfs_for_fd(fd), fd), -1, &u)) {
        espix_locks_drop(u.n, process);
        use_end(&u);
    }
}

/* What a mapping asks of the file behind its descriptor. */
static bool map_begin(int fd, use_t *u)
{
    return use_begin(get_local_fd(get_vfs_for_fd(fd), fd), -1, u);
}

void *espix_fs_page(int fd, uint64_t off, size_t len, bool write)
{
    use_t u;
    if (!map_begin(fd, &u)) {
        return NULL;
    }
    void *mem = NULL;
    if (write && (u.f->flags & O_ACCMODE) != O_RDWR) {
        errno = EACCES;
    } else {
        mem = espix_pages_get(u.l, u.n, off, len, write);
    }
    use_end(&u);
    return mem;
}

void espix_fs_page_put(int fd, uint64_t off)
{
    use_t u;
    if (map_begin(fd, &u)) {
        espix_pages_put(u.l, u.n, off);
        use_end(&u);
    }
}

void espix_fs_pages_trim(int fd)
{
    use_t u;
    if (map_begin(fd, &u)) {
        espix_pages_trim(u.l, u.n);
        use_end(&u);
    }
}

int espix_fs_msync(int fd, uint64_t off, size_t len)
{
    use_t u;
    if (!map_begin(fd, &u)) {
        return -errno;
    }
    int r = espix_pages_flush(u.l, u.n, off, len) ? 0 : -errno;
    if (r == 0 && u.n->dirty && espix_node_commit(u.l, u.n) != 0) {
        r = -errno;
    }
    use_end(&u);
    return r;
}

bool espix_fs_fd_path(int fd, char *out, size_t len)
{
    use_t u;
    if (!use_begin(get_local_fd(get_vfs_for_fd(fd), fd), -1, &u)) {
        return false;
    }
    const bool fits = strlcpy(out, u.n->path, len) < len;
    use_end(&u);
    if (!fits) {
        errno = ENAMETOOLONG;
    }
    return fits;
}

bool espix_fs_fd_name(int fd, char *out, size_t len)
{
    const int   local = get_local_fd(get_vfs_for_fd(fd), fd);
    const char *made  = espix_synth_fd(local) ? espix_synth_fd_name(local) : NULL;
    if (made != NULL) {
        return strlcpy(out, made, len) < len;
    }
    use_t u;
    if (!use_begin(local, -1, &u)) {
        return false;
    }
    const bool gone = u.n->unlinked;
    const int  n    = snprintf(out, len, "%s%s", (gone && u.n->was != NULL) ? u.n->was : u.n->path, gone ? " (deleted)" : "");
    use_end(&u);
    return n < (int)len;
}

/* ------------------------------------------------------------------ */
/* Directory and path operations                                       */
/* ------------------------------------------------------------------ */

/* *keep: whether names.c may have it. Not of a file with another name to change it by. */
static int stat_below(const lower_t *l, const char *p, struct stat *st, bool *keep)
{
    *keep = false;
    if (NO_LOWER(l->dir->stat_p)) {
        return espix_vfs_nolower(l);
    }

    if (!espix_mount_enter(l)) {
        return -1;
    }
    const int rc = l->dir->stat_p(l->ctx, p, st);
    if (rc == 0) {
        *keep = S_ISDIR(st->st_mode) || st->st_nlink <= 1;
        const node_t *const n = espix_node_at(l, p, st);
        if (n != NULL) {
            st->st_size   = n->size;    /* with what is written and not yet synced */
            st->st_nlink -= n->unlinked && st->st_nlink > 1;    /* the name it waits under */
        }
    }
    espix_mount_leave(l);
    if (rc != 0) {
        const synth_node_t *const prog = (errno == ENOENT) ? espix_bin_lookup(p) : NULL;
        if (prog == NULL) {
            return -1;
        }
        espix_bin_stat(prog, st);
        *keep = true;
        number_fill(l, p, st);
        return 0;
    }
    if (mode_fill(p, st) != 0) {
        return -1;
    }
    stat_fill(l, p, st);
    return 0;
}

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
int espix_vfs_lstat(const char *p, struct stat *st)
{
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
        char dir[ESPIX_PATH_MAX];
        strlcpy(dir, p, sizeof(dir));
        *strrchr(dir, '/') = '\0';
        errno = (espix_synth_lookup(dir) != NULL) ? ENOTDIR : ENOENT;
        return -1;
    }

    const lower_t *l = mount_by_path(p);

    int why;
    uint32_t gen;
    if (!espix_names_get(p, st, &why, &gen)) {
        bool keep;
        why = (stat_below(l, p, st, &keep) == 0) ? 0 : errno;
        /* Not on FAT, where one file answers to many spellings. */
        if (!espix_names_fold(l) && ((why == 0) ? keep : why == ENOENT)) {
            espix_names_put(p, st, why, gen);
        }
    }
    if (why != 0) {
        errno = why;
        return -1;
    }
    return 0;
}

const lower_t *espix_vfs_mount_of(const char *p)
{
    return mount_by_path(p);
}

static int vfs_stat(void *ctx, const char *path, struct stat *st)
{
    char buf[ESPIX_PATH_MAX];

    /* Its own stat first: for a path that is there and is no link, all there is to do. */
    if (resolve(path, buf, sizeof(buf), AS_IT_IS) == NULL) {
        return -1;
    }
    if (espix_vfs_lstat(buf, st) == 0 && !S_ISLNK(st->st_mode)) {
        return 0;
    }
    return (resolve(path, buf, sizeof(buf), FOLLOW) != NULL) ? espix_vfs_lstat(buf, st) : -1;
}

int espix_fs_lstat(const char *path, struct stat *st)
{
    RESOLVE_NAME_OR_FAIL(path, -1);
    return espix_vfs_lstat(p, st);
}

ssize_t espix_fs_readlink(const char *path, char *buf, size_t len)
{
    RESOLVE_NAME_OR_FAIL(path, -1);
    return espix_links_read(p, buf, len);
}

int espix_fs_real(const char *path, char *out, size_t len)
{
    return (resolve(path, out, len, FOLLOW) != NULL) ? 0 : -1;
}

int espix_fs_real_parent(const char *path, char *out, size_t len)
{
    return (resolve(path, out, len, FOLLOW_PARENT) != NULL) ? 0 : -1;
}

/* The mount a new name goes on, once it is known that it may: NULL with errno. */
static const lower_t *place_for(const char *p)
{
    struct stat st;
    if (espix_vfs_lstat(p, &st) == 0) {
        errno = EEXIST;
        return NULL;
    }
    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        errno = EROFS;
        return NULL;
    }
    const int err = espix_fs_access_check(p, ESPIX_FS_ACCESS_MKDIR, 0);
    if (err != 0) {
        errno = err;
        return NULL;
    }
    const lower_t *const l = mount_by_path(p);
    return espix_vfs_refuse_ro(l) ? NULL : l;
}

int espix_fs_symlink(const char *target, const char *path)
{
    RESOLVE_NAME_OR_FAIL(path, -1);
    CHANGES(p);

    if (target[0] == '\0' || strlen(target) >= ESPIX_PATH_MAX) {
        errno = (target[0] == '\0') ? ENOENT : ENAMETOOLONG;
        return -1;
    }
    const lower_t *const l = place_for(p);
    return (l == NULL) ? -1 : espix_links_make(l, target, p);
}

#define NAMES_MAX 65000        /* of one file, as ext4 has it */

static int vfs_link(void *ctx, const char *from, const char *to)
{
    char old[ESPIX_PATH_MAX];
    if (resolve(from, old, sizeof(old), FOLLOW_PARENT) == NULL) {
        return -1;
    }
    RESOLVE_NAME_OR_FAIL(to, -1);
    CHANGES(p);

    struct stat st;
    const lower_t *const l = (espix_vfs_lstat(old, &st) == 0) ? place_for(p) : NULL;
    if (l == NULL) {
        return -1;
    }
    const int why = (mount_by_path(old) != l || espix_synth_isdir(old) || espix_synth_under(old)) ? EXDEV
                  : (S_ISDIR(st.st_mode) || l->dir->link_p == NULL) ? EPERM
                  : (st.st_nlink >= NAMES_MAX) ? EMLINK : espix_fs_hardlink_check(old, &st);
    if (why != 0) {
        errno = why;
        return -1;
    }
    if (!espix_mount_enter(l)) {
        return -1;
    }
    const int r = l->dir->link_p(l->ctx, old, p);
    espix_mount_leave(l);
    espix_names_forget_file(old);
    return r;
}

int espix_fs_mknod(const char *path, mode_t mode, uint64_t *id)
{
    RESOLVE_NAME_OR_FAIL(path, -1);
    CHANGES(p);

    const lower_t *const l = place_for(p);
    return (l == NULL) ? -1 : espix_links_mknod(l, p, mode, id);
}

int espix_fs_sock(const char *path, uint64_t *id)
{
    struct stat st;
    RESOLVE_OR_FAIL(path, -1);

    if (espix_vfs_lstat(p, &st) != 0) {
        return -1;
    }
    const int why = S_ISSOCK(st.st_mode) ? espix_fs_may(p, W_OK) : ECONNREFUSED;
    if (why != 0) {
        errno = why;
        return -1;
    }
    return espix_links_id(p, id);
}

int espix_fs_fifo(const char *path, int flags, struct stat *st, uint64_t *id)
{
    RESOLVE_OR_FAIL(path, -1);

    if (espix_vfs_lstat(p, st) != 0) {
        return -1;
    }
    const int why = S_ISFIFO(st->st_mode) ? espix_fs_access_check(p, ESPIX_FS_ACCESS_OPEN, flags) : ENXIO;
    if (why != 0) {
        errno = why;
        return -1;
    }
    return espix_links_id(p, id);
}

static int vfs_unlink(void *ctx, const char *path)
{
    RESOLVE_NAME_OR_FAIL(path, -1);
    CHANGES(p);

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
    if (espix_vfs_refuse_ro(l)) {
        return -1;
    }
    if (NO_LOWER(l->dir->unlink_p)) {
        return espix_vfs_nolower(l);
    }
    if (!espix_mount_enter(l)) {
        return -1;
    }
    node_t *const n = espix_node_find(l, p);
    const int r = (n != NULL) ? espix_node_unlink(l, n) : l->dir->unlink_p(l->ctx, p);
    espix_mount_leave(l);
    return bin_kept(p, r);
}

static int rename_to(const char *src, const char *dst, bool only_new)
{
    char abs_src[ESPIX_PATH_MAX];
    char abs_dst[ESPIX_PATH_MAX];

    /* No errno of its own: resolve() has set the right one, and overwriting it
     * here would report a path outside the root as merely too long. */
    if (resolve(src, abs_src, sizeof(abs_src), FOLLOW_PARENT) == NULL ||
        resolve(dst, abs_dst, sizeof(abs_dst), FOLLOW_PARENT) == NULL) {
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
    if (espix_vfs_refuse_ro(l)) {
        return -1;
    }

    if (NO_LOWER(l->dir->rename_p)) {
        return espix_vfs_nolower(l);
    }
    if (!espix_mount_enter(l)) {
        return -1;
    }
    struct stat st;
    int r = -1;
    if (only_new && !NO_LOWER(l->dir->stat_p) && l->dir->stat_p(l->ctx, abs_dst, &st) == 0) {
        errno = EEXIST;
    } else {
        r = espix_node_rename(l, abs_src, abs_dst);
    }
    espix_mount_leave(l);
    /* A directory takes the names under it along. */
    const int why = errno;
    espix_fs_forget_names();
    changed();
    errno = why;
    return bin_kept(abs_src, r);
}

static int vfs_rename(void *ctx, const char *src, const char *dst)
{
    return rename_to(src, dst, false);
}

int espix_fs_rename_new(const char *src, const char *dst)
{
    return rename_to(src, dst, true);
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
        dir_map_set(pdir, l, espix_bin_dir_open(p), hash_more(HASH_START, (p[1] == '\0') ? "" : p, espix_names_fold(l)));
    }
    return pdir;
}

uint64_t espix_fs_entry_ino(DIR *pdir, const struct dirent *de)
{
    const lower_t *const l = espix_synth_dirp(pdir) ? NULL : mount_by_dir(pdir);
    if (l == NULL) {
        return 0;
    }
    if (l->meta != NULL && l->meta->entry_ino != NULL) {
        return l->meta->entry_ino(pdir);
    }
    const bool fold = espix_names_fold(l);
    return hash_more(hash_more(dir_map_hash(pdir), "/", fold), de->d_name, fold);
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
    espix_bin_dir_t *const bin = dir_map_bin(pdir);
    if (bin == NULL) {
        return LOWER(l->dir->readdir_p(l->ctx, pdir));
    }
    if (!espix_bin_dir_files_done(bin)) {
        const int why = errno;
        errno = 0;
        struct dirent *const de = LOWER(l->dir->readdir_p(l->ctx, pdir));
        if (de != NULL) {
            espix_bin_dir_seen(bin, de->d_name);
        }
        if (de != NULL || errno != 0) {
            return de;
        }
        errno = why;
    }
    return espix_bin_dir_next(bin);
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
    if (dir_map_bin(pdir) != NULL) {
        errno = 0;
        const struct dirent *const de = vfs_readdir(ctx, pdir);
        if (de != NULL) {
            *entry = *de;
        }
        *out = (de != NULL) ? entry : NULL;
        return (de != NULL) ? 0 : errno;
    }
    if (NO_LOWER(l->dir->readdir_r_p)) {
        return espix_vfs_nolower(l);
    }
    return LOWER(l->dir->readdir_r_p(l->ctx, pdir, entry, out));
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
    const espix_bin_dir_t *const bin = dir_map_bin(pdir);
    const long at = (bin != NULL) ? espix_bin_dir_tell(bin) : -1;
    if (at >= 0) {
        return at;
    }
    return NO_LOWER(l->dir->telldir_p) ? espix_vfs_nolower(l)
                                       : LOWER(l->dir->telldir_p(l->ctx, pdir));
}

static void vfs_seekdir(void *ctx, DIR *pdir, long offset)
{
    if (espix_synth_dirp(pdir)) {
        espix_synth_seekdir(pdir, offset);
        return;
    }
    espix_bin_dir_t *const bin = dir_map_bin(pdir);
    if (bin != NULL && espix_bin_dir_seek(bin, offset)) {
        return;
    }
    const lower_t *l = mount_by_dir(pdir);
    if (l != NULL && !NO_LOWER(l->dir->seekdir_p)) {
        espix_proc_nokill_enter();
        l->dir->seekdir_p(l->ctx, pdir, offset);
        espix_proc_nokill_leave();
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
    const int rc = NO_LOWER(l->dir->closedir_p) ? espix_vfs_nolower(l)
                                                : LOWER(l->dir->closedir_p(l->ctx, pdir));
    dir_map_clear(pdir);
    return rc;
}

static int vfs_mkdir(void *ctx, const char *name, mode_t mode)
{
    RESOLVE_NAME_OR_FAIL(name, -1);
    CHANGES(p);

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
    if (err != 0 || espix_vfs_refuse_ro(l)) {
        /* A name that is taken says so first, as on Linux: mkdir -p relies on it. */
        const int why = (err != 0) ? err : errno;
        struct stat st;
        errno = (espix_vfs_lstat(p, &st) == 0) ? EEXIST : why;
        return -1;
    }
    if (NO_LOWER(l->dir->mkdir_p)) {
        return espix_vfs_nolower(l);
    }
    struct stat st;
    if (!espix_synth_isdir(p) && espix_vfs_lstat(p, &st) == 0) {
        errno = EEXIST;
        return -1;
    }

    const int rc = LOWER(l->dir->mkdir_p(l->ctx, p, mode));
    if (rc == 0) {
        espix_names_forget(p);
        espix_fs_claim(p, mode);
    }
    return rc;
}

static int vfs_rmdir(void *ctx, const char *name)
{
    RESOLVE_NAME_OR_FAIL(name, -1);
    CHANGES(p);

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
    if (espix_vfs_refuse_ro(l)) {
        return -1;
    }
    struct stat st;
    if (espix_vfs_lstat(p, &st) == 0 && !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return NO_LOWER(l->dir->rmdir_p) ? espix_vfs_nolower(l) : LOWER(l->dir->rmdir_p(l->ctx, p));
}

static int vfs_truncate(void *ctx, const char *path, off_t length)
{
    RESOLVE_OR_FAIL(path, -1);
    CHANGES(p);

    if (espix_links_type(p) != 0) {
        errno = EINVAL;
        return -1;
    }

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
    if (espix_vfs_refuse_ro(l)) {
        return -1;
    }
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    if (NO_LOWER(l->ops->open_p)) {
        return espix_vfs_nolower(l);
    }
    if (!espix_mount_enter(l)) {
        return -1;
    }
    bool created;
    int  r = -1;
    node_t *const n = espix_node_open(l, p, O_WRONLY, 0, &created);
    if (n != NULL) {
        const bool ok  = espix_node_truncate(l, n, length);
        const int  why = errno;
        r = espix_node_close(l, n, true);
        if (!ok) {
            errno = why;
            r = -1;
        }
    }
    espix_mount_leave(l);
    return bin_kept(p, r);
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
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    use_t u;
    if (!use_begin(fd, O_RDONLY, &u)) {
        if (errno == EBADF && file_of(fd) != NULL && file_of(fd)->refs > 0) {
            errno = EINVAL;         /* open, but not for writing */
        }
        return -1;
    }
    const bool ok = espix_node_truncate(u.l, u.n, length);
    use_end(&u);
    return ok ? 0 : -1;
}

static int vfs_access(void *ctx, const char *path, int want)
{
    RESOLVE_OR_FAIL(path, -1);

    const int err = espix_fs_may(p, want);
    if (err != 0) {
        errno = err;
        return -1;
    }
    return ((want & W_OK) && !espix_synth_under(p) && espix_vfs_refuse_ro(mount_by_path(p))) ? -1 : 0;
}

static int set_time(const char *path, const struct utimbuf *times, follow_t how)
{
    RESOLVE_AS(path, how, -1);
    CHANGES(p);

    /* The owner may set any time; "now" is for whoever may write, too. */
    int err = espix_fs_admin_check(p, false);
    if (err == EPERM) {
        const int may = espix_fs_may(p, (times == NULL) ? W_OK : F_OK);
        err = (times == NULL || may != 0) ? may : EPERM;
    }
    if (err != 0) {
        errno = err;
        return -1;
    }

    if (espix_synth_isdir(p) || espix_synth_under(p)) {
        errno = EROFS;
        return -1;
    }
    const lower_t *l = mount_by_path(p);
    if (espix_vfs_refuse_ro(l)) {
        return -1;
    }
    if (NO_LOWER(l->dir->utime_p)) {
        return espix_vfs_nolower(l);
    }
    if (!espix_mount_enter(l)) {
        return -1;
    }
    /* Synced first, or the sync to come would stamp its own time over this one. */
    node_t *const n = espix_node_find(l, p);
    if (n != NULL && n->dirty) {
        (void)espix_node_sync(l, n);
    }
    const int r = l->dir->utime_p(l->ctx, p, times);
    espix_mount_leave(l);
    return bin_kept(p, r);
}

static int vfs_utime(void *ctx, const char *path, const struct utimbuf *times)
{
    return set_time(path, times, FOLLOW);
}

int espix_fs_lutime(const char *path, const struct utimbuf *times)
{
    return set_time(path, times, FOLLOW_PARENT);
}

/* ------------------------------------------------------------------ */
/* The tables                                                          */
/* ------------------------------------------------------------------ */

/*
 * No termios or select: this is a filesystem, not a device.
 */
static const esp_vfs_dir_ops_t s_espix_vfs_dir = {
    .stat_p      = &vfs_stat,
    .link_p      = &vfs_link,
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
    .access_p    = &vfs_access,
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

    for (size_t i = 0; i < MOUNTS && s_mounts[i].lock == NULL; i++) {
        s_mounts[i].turn = xSemaphoreCreateMutexStatic(&s_mounts[i].turn_mem);
        s_mounts[i].lock = xSemaphoreCreateMutexStatic(&s_mounts[i].lock_mem);
    }
    espix_names_init();
    lower_t *root = &s_mounts[0];
    portENTER_CRITICAL(&s_mount_lock);
    root->ops      = lower_ops;
    root->dir      = lower_ops->dir;
    root->ctx      = lower_ctx;
    root->prefix[0] = '\0';
    root->len      = 0;
    /* littlefs carries espix's own mode and owner attributes. */
    root->metadata = ESPIX_FS_META_ESPIX;
    root->owner_uid = ESPIX_FS_OWNER_RULE;
    root->owner_gid = ESPIX_FS_OWNER_RULE;
    root->id       = 1;
    root->used     = true;
    portEXIT_CRITICAL(&s_mount_lock);
    espix_node_clear_unlinked(root);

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
     * wrong and no help at all.
     */
    return err;
}

esp_err_t espix_vfs_add_mount(const espix_fs_mount_t *m, const esp_vfs_fs_ops_t *ops, void *ctx,
                              espix_fs_meta_t metadata, const espix_fs_meta_ops_t *meta)
{
    const char *const prefix = m->path;

    if (ops == NULL || ctx == NULL || ops->dir == NULL) {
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

    for (size_t i = 1; i < MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, prefix) == 0) {
            portEXIT_CRITICAL(&s_mount_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }

    lower_t *slot = NULL;
    for (size_t i = 1; i < MOUNTS; i++) {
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
    slot->owner_uid = m->uid;
    slot->owner_gid = m->gid;
    slot->read_only = (m->flags & ESPIX_FS_RDONLY) != 0;
    slot->id       = (uint8_t)((slot - s_mounts) + 1);
    slot->memory   = meta != NULL && meta->memory;
    slot->from     = *m;
    slot->used     = true;

    portEXIT_CRITICAL(&s_mount_lock);
    espix_node_clear_unlinked(slot);
    espix_fs_forget_names();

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
    for (size_t i = 1; i < MOUNTS; i++) {
        if (s_mounts[i].used && strcmp(s_mounts[i].prefix, prefix) == 0) {
            slot = &s_mounts[i];
            break;
        }
    }
    if (slot == NULL) {
        portEXIT_CRITICAL(&s_mount_lock);
        return ESP_ERR_NOT_FOUND;
    }

    portEXIT_CRITICAL(&s_mount_lock);

    /* Behind whatever is under way on it, an open included. */
    espix_mount_lock(slot);
    portENTER_CRITICAL(&s_mount_lock);

    /* Refused while a file or a directory is open on it: nothing can take one back from its holder. */
    bool busy = !slot->used || espix_node_any(slot);
    for (size_t i = 0; i < ESPIX_FS_DIRS && !busy; i++) {
        busy = s_dir_map[i].mount == slot->id;
    }
    if (busy) {
        portEXIT_CRITICAL(&s_mount_lock);
        espix_mount_leave(slot);
        return ESP_ERR_INVALID_STATE;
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
    espix_mount_leave(slot);
    espix_fs_forget_names();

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

bool espix_vfs_mount_info_of(const char *abs_path, espix_fs_mount_t *out)
{
    const lower_t *const l = mount_by_path(abs_path);

    portENTER_CRITICAL(&s_mount_lock);
    *out = l->from;
    portEXIT_CRITICAL(&s_mount_lock);
    return out->path[0] != '\0';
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
