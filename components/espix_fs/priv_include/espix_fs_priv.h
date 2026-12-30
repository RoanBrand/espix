/* Internal to the espix_fs component: the seam between espix's VFS and the
 * access policy it consults. */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_vfs_ops.h"

#include "espix_fs.h"
#include "espix_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Operations espix's VFS asks about before forwarding them.
 *
 * `stat` is absent on purpose: POSIX gates it on search permission for each
 * parent directory, which resolving the path has checked already.
 */
typedef enum {
    ESPIX_FS_ACCESS_OPEN,
    ESPIX_FS_ACCESS_OPENDIR,
    ESPIX_FS_ACCESS_UNLINK,
    ESPIX_FS_ACCESS_RENAME,
    ESPIX_FS_ACCESS_MKDIR,
    ESPIX_FS_ACCESS_RMDIR,
    ESPIX_FS_ACCESS_TRUNCATE,
} espix_fs_access_t;

/*
 * May the caller do `op` to `abs_path`? Returns 0 to allow, or the errno to
 * refuse with (EACCES, EPERM).
 *
 * `flags` carries the open flags for ESPIX_FS_ACCESS_OPEN and is 0 otherwise.
 */
int espix_fs_access_check(const char *abs_path, espix_fs_access_t op, int flags);

/* 0, or EACCES when a folder on the way to a path is not the caller's to search. The path is as it was after. */
int espix_fs_search_check(char *abs_path);

/* access(2) for the caller: R_OK, W_OK and X_OK, or F_OK. 0 or an errno. */
int espix_fs_may(const char *abs_path, int want);

/*
 * May the caller change `abs_path`'s mode or owner?
 *
 * chmod and chown do not go through the VFS -- they are espix_fs calls that
 * write a littlefs attribute directly -- so espix_fs_access_check() never sees
 * them and cannot be what protects them. Without this, any user could take
 * ownership of any file, which makes every other check pointless.
 *
 * Returns 0 to allow, or EPERM. Changing the owner is root's alone, the way
 * chown(2) restricts it; changing the mode needs only to be the owner.
 */
int espix_fs_admin_check(const char *abs_path, bool changing_owner);

/*
 * Give a just-created path the caller's ownership, and the mode it was created
 * with (open(2)'s or mkdir(2)'s, through the umask).
 *
 * The ownership rule covers the ordinary case -- files under a home belong to
 * whoever lives there -- and this covers the rest: a file created in a
 * directory somebody has chmod'd or chowned into general use would otherwise be
 * born belonging to root, and its own creator could not then write it.
 *
 * On the rootfs every file a process creates is stamped, so stat() reads the
 * record rather than opening the file; what espix creates itself is stamped by
 * espix_fs_stamp_missing().
 */
void espix_fs_claim(const char *abs_path, mode_t mode);

/* Who owns what the caller makes. */
void espix_fs_creator(uint16_t *uid, uint16_t *gid);

/* 0, or EACCES for a link in a shared folder such as /tmp that neither the caller nor the folder's owner
 * made: Linux's fs.protected_symlinks. `st` is the link's own. */
int espix_fs_link_check(const char *link, const struct stat *st);

/* 0, or EPERM where the caller may not give the file at `path` another name: it is somebody else's and not one
 * to read and write, or a program with rights of its own. Linux's fs.protected_hardlinks. */
int espix_fs_hardlink_check(const char *path, const struct stat *st);

/* What stat() last said of a path (names.c). A miss gives the count to hand back with the answer. */
void espix_names_init(void);
bool espix_names_get(const char *path, struct stat *st, int *err, uint32_t *gen);
void espix_names_put(const char *path, const struct stat *st, int err, uint32_t gen);
/* The same for a link's target, kept with what stat() said of the link. */
bool espix_names_link_get(const char *path, char *target, size_t len, uint32_t *gen);
void espix_names_link_put(const char *path, const char *target, uint32_t gen);
/* After a change: to a file itself; and to a name, which is its directory's as well. */
void espix_names_forget_file(const char *path);
void espix_names_forget(const char *path);

/* A path's mode and owner from one lookup: stat and the permission check want both, and a
 * lookup can cost the rule's open of the file. The mode has S_IFLNK too, for a link. `st` as for espix_fs_mode(). Negative errno
 * when the mode cannot be decided, out of memory say. */
int espix_fs_mode_owner(const char *abs_path, const struct stat *st, mode_t *mode,
                        uint16_t *uid, uint16_t *gid);

/* A file's record as its creator made it, in one write. */
esp_err_t espix_fs_stamp(const char *abs_path, mode_t mode, uint16_t uid, uint16_t gid);

/*
 * May the calling process name `abs_path` at all?
 *
 * True unless the caller is a process with a root and the path falls outside
 * it. Raised tasks are always true -- espix reaching a file of its own is not
 * the confined process asking.
 *
 * Two callers, and they are not redundant. The VFS asks in resolve(), which
 * covers every path operation that goes through the VFS; espix_fs_admin_check()
 * asks because chmod and chown do not, for the same reason that function exists
 * at all. `abs_path` must already be resolved and normalised, so that ".."
 * cannot be used to spell a way out.
 */
bool espix_fs_root_permits(const char *abs_path);

/*
 * A mount prefix's maximum length, including the NUL. Internal: callers pass
 * mount points, they do not size anything with this.
 */
#define ESPIX_FS_PREFIX_MAX  32

/*
 * Publish espix's VFS as the root, forwarding to the filesystem described by
 * `lower_ops` and `lower_ctx` (as returned by esp_littlefs_mount()).
 */
esp_err_t espix_vfs_register_root(const esp_vfs_fs_ops_t *lower_ops,
                                  void *lower_ctx);

/*
 * Where a mount's modes and owners come from. One precedence, applied in this
 * order, and the reason there is only one:
 *
 *   LOWER   the filesystem keeps them -- ext, in its inodes. What its own stat
 *           returns is the answer, and nothing above it may override that: a
 *           volume carrying its own permissions is the one case where espix has
 *           nothing to add.
 *   ESPIX   espix keeps them for a filesystem that keeps none -- littlefs, in a
 *           user attribute. Stored, so a write has somewhere to go and chmod and
 *           chown work.
 *   NONE    neither, so the mount answers for what it holds: the uid and gid of
 *           whoever mounted it, and the rule for anything still unanswered (FAT).
 */
typedef enum {
    ESPIX_FS_META_NONE = 0,
    ESPIX_FS_META_ESPIX,
    ESPIX_FS_META_LOWER,
} espix_fs_meta_t;

/*
 * How a mounted filesystem is asked to change a mode and an owner, for one that
 * keeps them itself -- ext, whose inodes carry both. NULL for everything else:
 * FAT keeps neither, and the rootfs keeps espix's own attributes, which mode.c
 * writes directly.
 *
 * Both fields are always passed, not only the one the caller changed: whatever
 * they did not change has already been filled in from what the filesystem
 * reported, so an implementation may set both without clobbering either.
 * Returns 0, or -1 with errno set, like a VFS op.
 */
void espix_fs_ext_sync_all(void);

typedef struct {
    int  (*setattr)(void *ctx, const char *abs_path, mode_t mode,
                    uint16_t uid, uint16_t gid);
    /* Symbolic links, or NULL for a filesystem without them; readlink answers the target's length. */
    int     (*symlink)(void *ctx, const char *target, const char *abs_path, uint16_t uid, uint16_t gid);
    ssize_t (*readlink)(void *ctx, const char *abs_path, char *buf, size_t len);
    /* A Unix socket's name or a named pipe, likewise: `mode` has the type. */
    int     (*mknod)(void *ctx, const char *abs_path, mode_t mode, uint16_t uid, uint16_t gid);
    /* The number of the entry readdir() gave last; NULL for a filesystem without numbers. */
    uint32_t (*entry_ino)(DIR *dir);
    void  *ctx;
    bool   memory;      /* its files are their pages (mem.c) */
} espix_fs_meta_ops_t;

/*
 * A second filesystem at `m->path` ("/mnt"), reached through espix's VFS so the
 * permission check applies there too -- which is the whole reason it is a table
 * in here rather than another esp_vfs registration. The caller owns the
 * filesystem: this only routes to it.
 *
 * `metadata` says where that filesystem's modes and owners come from, which is
 * what decides whether chmod and chown have anywhere to write, and `meta` is how
 * to write them there -- NULL for a filesystem that has no such thing.
 *
 * espix_vfs_del_mount() answers ESP_ERR_INVALID_STATE while a file or directory
 * is still open on the mount: a lower filesystem's fd cannot be revoked, so the
 * caller has to close up first.
 */
esp_err_t espix_vfs_add_mount(const espix_fs_mount_t *m, const esp_vfs_fs_ops_t *ops,
                              void *ctx, espix_fs_meta_t metadata,
                              const espix_fs_meta_ops_t *meta);
esp_err_t espix_vfs_del_mount(const char *prefix);

/* Where this path's modes and owners come from. See espix_fs_meta_t. */
espix_fs_meta_t espix_vfs_metadata(const char *abs_path);

/* How to change them, or NULL where the filesystem has no such thing. */
const espix_fs_meta_ops_t *espix_vfs_meta_ops(const char *abs_path);

/*
 * A mount whose owner the rule decides: the root, and any filesystem that
 * carries ownership itself. The same value as ESPIX_FS_KEEP_ID because it means
 * the same thing -- leave this to something else.
 */
#define ESPIX_FS_OWNER_RULE ((uint16_t)0xFFFF)

/*
 * The owner of the mount a path belongs to, when that mount keeps no ownership
 * of its own -- the uid and gid of whoever mounted it, which is the shape Linux
 * gives a removable volume with uid= and gid=. False means the rule answers, as
 * it does for the rootfs and everything under it.
 */
bool espix_vfs_mount_owner(const char *abs_path, uint16_t *uid, uint16_t *gid);

/* The mount a path is on; false for the root. */
bool espix_vfs_mount_info_of(const char *abs_path, espix_fs_mount_t *out);

/* Changes to the root, or to the mount holding a path, answer EROFS. */
void espix_vfs_root_set_read_only(bool read_only);
/* The root with no filesystem below it: read-only, with no stored metadata. */
void espix_vfs_root_set_absent(const esp_vfs_fs_ops_t *ops, void *ctx);
bool espix_vfs_read_only(const char *abs_path);

/* True once espix_fs_mount_dead() has marked a mount's device gone. fat.c asks
 * before syncing a volume on unmount, which is the write that would otherwise go
 * through a released block device. */
bool espix_vfs_mount_dead(const char *path);

/* Keeps the volume mounted at path from being unmounted until espix_vfs_release(): NULL when there is none, or with *dead when
 * its device has gone. */
struct lower;
const struct lower *espix_vfs_hold(const char *path, bool *dead);
void espix_vfs_release(const struct lower *l);


/* ------------------------------------------------------------------ */
/* Device nodes -- see dev.c                                           */
/* ------------------------------------------------------------------ */

/*
 * Device fds occupy the top of the range esp_vfs can carry. Its `local_fd_t` is
 * a uint8_t on every target but Linux, so anything above 255 is silently
 * truncated -- which is why this is 240 and not something conspicuous like
 * 0x1000. vfs_open() refuses a lower-filesystem fd that reaches the base, so
 * the reservation is enforced rather than assumed.
 */
/*
 * One synthetic filesystem: a fixed node table, optionally with dynamic nodes
 * (the /dev block-device pool). The engine that reads them is synth.c; the two
 * trees are dev.c and proc.c.
 */
typedef enum {
    SYNTH_NULL,     /* /dev/null: reads EOF, writes are swallowed */
    SYNTH_ZERO,     /* /dev/zero: reads zeros, writes are swallowed */
    SYNTH_TTY,      /* /dev/tty: a name; a process's own open of it is umode_sys.c's */
    SYNTH_RANDOM,   /* /dev/random and /dev/urandom: the hardware RNG; writes are swallowed */
    SYNTH_APP,      /* an application partition: read-only raw image */
    SYNTH_BLOCK,    /* a named block device: a name, open refuses */
    SYNTH_TEXT,     /* generated on read by gen() */
    SYNTH_DIR,      /* a directory a tree lists dynamically: /proc/<pid> */
    SYNTH_LINK,     /* a symbolic link to what gen() says */
} synth_kind_t;

typedef struct synth_node {
    const char  *path;
    synth_kind_t kind;
    mode_t       mode;
    uint64_t     size;      /* SYNTH_BLOCK; of SYNTH_TEXT the most it may be, where that is over 1 KB */
    uint8_t      subtype;   /* SYNTH_APP only */
    /* SYNTH_TEXT only: fill buf with up to cap bytes and return the length.
     * Called on every read, which is what makes the file cost nothing at rest
     * and report the value as of the read rather than of the mount. */
    size_t     (*gen)(char *buf, size_t cap);
    /* Or this, for a file generated about one thing: a pid. */
    size_t     (*gen_key)(char *buf, size_t cap, int32_t key);
    int32_t      key;
} synth_node_t;

typedef struct synth_tree {
    const char         *prefix;      /* "/dev", "/proc" */
    size_t              prefix_len;
    const synth_node_t *nodes;
    int                 count;
    /* Optional dynamic nodes. Both set, or both NULL. dyn_lookup() answers
     * files only; a directory is dyn_isdir()'s. */
    const synth_node_t *(*dyn_at)(int nth);
    const synth_node_t *(*dyn_lookup)(const char *abs_path);
    /* Optional directories below the tree's own: /proc/<pid>/task. */
    bool                (*dyn_isdir)(const char *abs_path);
    const synth_node_t *(*dyn_dir_at)(const char *abs_path, int nth);
    /* Optional: the owner of a directory the tree answers for, e.g.
     * /proc/<pid>. Files get their uid from their node. */
    bool                (*dyn_stat)(const char *abs_path, struct stat *st);
} synth_tree_t;

/* The top of a local descriptor's byte, above every file's key (vfs.c). */
#define ESPIX_SYNTH_FD_BASE   224
#define ESPIX_SYNTH_FD_COUNT  ESPIX_SIZE(32, 12)
#define ESPIX_SYNTH_DIR_MAX    8
#define ESPIX_SYNTH_TREES_MAX  4

void        espix_synth_init(void);
void        espix_synth_ensure_mounts(void);
void        espix_synth_register_tree(const synth_tree_t *tree);
const synth_tree_t *espix_fs_dev_tree(void);
const synth_tree_t *espix_fs_proc_tree(void);
const synth_tree_t *espix_fs_sys_tree(void);
void                espix_fs_sys_init(void);
void                espix_fs_proc_init(void);

/* The kernel's program at a path in /bin, whether or not a file has the name too (bin.c); its stat(). */
const synth_node_t *espix_bin_lookup(const char *abs_path);
void                espix_bin_stat(const synth_node_t *n, struct stat *st);

/* What an open /bin needs to list them after its files: NULL for any other directory. free() ends it. */
typedef struct espix_bin_dir espix_bin_dir_t;
espix_bin_dir_t *espix_bin_dir_open(const char *abs_path);
void             espix_bin_dir_seen(espix_bin_dir_t *d, const char *name);
bool             espix_bin_dir_files_done(const espix_bin_dir_t *d);
struct dirent   *espix_bin_dir_next(espix_bin_dir_t *d);
/* -1 while the position is still among the files; and seek says whether it is past them. */
long             espix_bin_dir_tell(const espix_bin_dir_t *d);
bool             espix_bin_dir_seek(espix_bin_dir_t *d, long offset);

/* NULL when the path is not a device. The handle is opaque to vfs.c. */
const void *espix_synth_lookup(const char *abs_path);
void        espix_synth_stat(const void *handle, struct stat *st);
int         espix_synth_open(const void *handle, int flags);
/* A descriptor's second reference to an open device, for dup; espix_synth_close() drops one. 0, or -1 and errno. */
int         espix_synth_ref(int fd);

/*
 * The virtual /dev directory. Its entries are the device table, and nothing
 * in it reaches littlefs, so whatever an older image left there is invisible.
 */
bool        espix_synth_isdir(const char *abs_path);
bool        espix_synth_under(const char *abs_path);
/* The link a path is, or goes through; NULL for none. */
const synth_node_t *espix_synth_link(const char *abs_path);

/* A directory's own stat, when its tree supplies one (dyn_stat); false when
 * this is not a tree path or the tree has nothing to say about it. */
bool        espix_synth_stat_path(const char *abs_path, struct stat *st);
bool        espix_synth_mode(const char *abs_path, mode_t *out);
void        espix_synth_dir_stat(struct stat *st);

DIR        *espix_synth_opendir(const char *abs_path);
const char    *espix_synth_fd_name(int fd);
/* What a generated file or link says now: its length. */
size_t         espix_synth_text(const synth_node_t *n, char *buf, size_t cap);
struct dirent *espix_synth_readdir(DIR *pdir);
int         espix_synth_readdir_r(DIR *pdir, struct dirent *entry,
                                struct dirent **out);
long        espix_synth_telldir(DIR *pdir);
void        espix_synth_seekdir(DIR *pdir, long offset);
int         espix_synth_closedir(DIR *pdir);

/* True for a DIR that espix_synth_opendir() handed out, so vfs.c can route. */
bool        espix_synth_dirp(DIR *pdir);

static inline bool espix_synth_fd(int fd)
{
    return fd >= ESPIX_SYNTH_FD_BASE;
}

int     espix_synth_close(int fd);
ssize_t espix_synth_read(int fd, void *dst, size_t size);
ssize_t espix_synth_pread(int fd, void *dst, size_t size, off_t off);
ssize_t espix_synth_write(int fd, const void *data, size_t size);
off_t   espix_synth_lseek(int fd, off_t off, int whence);
int     espix_synth_fstat(int fd, struct stat *st);
int     espix_synth_fsync(int fd);

#ifdef __cplusplus
}
#endif
