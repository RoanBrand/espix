/*
 * What the two halves of espix's VFS share: vfs.c, the namespace and its descriptors, and node.c, the
 * files in use on the filesystems below.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_vfs_ops.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"
#include "espix_mem.h"

/* Opens at once in the whole system, and so files in use. */
#define ESPIX_FS_FD_MAX ESPIX_SIZE(96, 40)

/* The layer below: one filesystem, mounted. */
typedef struct lower {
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
     * but every lookup returns s_dead instead, whose ops are all NULL, and
     * espix_mount_enter() refuses: EIO either way.
     */
    bool                     dead;
    /* Changes answer EROFS: a read-only mount, or the root with no filesystem or after a flash error. */
    bool                     read_only;
    /*
     * Held across each use of the mount's files and names, so an open, a rename and an unlink see one
     * state. It costs no parallelism: each filesystem below has one lock of its own. `turn` makes it
     * fair: FreeRTOS lets a task in a loop take a mutex back before the one it woke has run. Made for
     * every entry when the root is mounted.
     */
    SemaphoreHandle_t        lock;
    SemaphoreHandle_t        turn;      /* held by the one to get `lock` next */
    int                      waiting;
    StaticSemaphore_t        lock_mem, turn_mem;
    uint8_t                  id;        /* its place in the table, +1 */
    espix_fs_mount_t         from;      /* espix_fs_mount_info()'s answer */
    bool                     memory;    /* a file is its pages, with nothing below (mem.c) */
} lower_t;

/*
 * A file in use: Linux's inode. The filesystem below has it open once, whatever number of opens there
 * are here, so what one writes the others read at once. LittleFS and FatFs give each open of their own
 * a separate view, and the last to close wins. Changed only with its mount's lock held.
 */
typedef struct {
    char    *path;          /* as the namespace spells it; follows a rename */
    char    *moving;        /* the path it gets if the rename under way succeeds */
    char    *was;           /* a removed one's last name, or NULL */
    off_t    size;
    off_t    pos;           /* where the open below stands, -1 when unknown */
    uint64_t ino;           /* 0 on a filesystem without inode numbers */
    int      lower_fd;      /* -1 after a reopen that failed: every use is EIO */
    uint16_t refs;          /* opens */
    uint8_t  mount;         /* index into s_mounts, +1; 0 = free */
    bool     writable;      /* lower_fd is open for writing */
    bool     dirty;         /* written since its last sync */
    bool     failed;        /* a write failed, so the open below may hold less than was accepted */
    bool     unlinked;      /* removed, and kept out of sight until its last close */
    struct espix_file_lock *locks;
    struct espix_file_part *parts;      /* its pages, while it is mapped (pages.c) */
    int      nparts, capparts;
} node_t;

/* Refuse rather than crash when the layer below does not implement something. */
#define NO_LOWER(expr) ((expr) == NULL)
int  espix_vfs_nolower(const lower_t *l);       /* -1: no such operation below, or EIO once the device has gone */
bool espix_vfs_refuse_ro(const lower_t *l);     /* true, with EROFS, on a read-only mount */

/* The mount's lock, with the caller marked as in a filesystem call. False, with EIO, once the device has gone. */
bool espix_mount_enter(const lower_t *l);
void espix_mount_lock(const lower_t *l);        /* whether or not the device is there; released by the same leave */
void espix_mount_leave(const lower_t *l);

/* All with the mount entered. A path is absolute, as the namespace spells it. Errors are in errno. */
/* FAT: one file answers to spellings that differ by more than case. */
bool espix_names_fold(const lower_t *l);
node_t *espix_node_find(const lower_t *l, const char *path);
node_t *espix_node_at(const lower_t *l, const char *path, const struct stat *st);   /* open by any of its names; `st` is what is below */
node_t *espix_node_open(const lower_t *l, const char *path, int flags, int mode, bool *created);
int     espix_node_close(const lower_t *l, node_t *n, bool writer);
void    espix_node_drop(node_t *n);             /* one open fewer on a mount whose device has gone */
ssize_t espix_node_read(const lower_t *l, node_t *n, void *dst, size_t size, off_t from);
ssize_t espix_node_get(const lower_t *l, node_t *n, void *dst, size_t size, off_t from);    /* whatever its mapped pages say */
ssize_t espix_node_write(const lower_t *l, node_t *n, const void *src, size_t size, off_t at);
bool    espix_node_truncate(const lower_t *l, node_t *n, off_t len);
int     espix_node_sync(const lower_t *l, node_t *n);
int     espix_node_commit(const lower_t *l, node_t *n);     /* only what was written below */
void    espix_node_sync_all(const lower_t *l);
int     espix_node_unlink(const lower_t *l, node_t *n);
int     espix_node_rename(const lower_t *l, const char *src, const char *dst);
bool    espix_node_any(const lower_t *l);
void    espix_node_clear_unlinked(const lower_t *l);

/* The mount a path is on, and what stat says of the path itself: resolved, with no link followed. */
const lower_t *espix_vfs_mount_of(const char *p);
int     espix_vfs_lstat(const char *p, struct stat *st);

/* The type of a file that stands for something else, of which the rootfs keeps the type itself; 0 for any other. */
static inline mode_t espix_fs_special(mode_t mode)
{
    const mode_t type = mode & S_IFMT;
    return (type == S_IFLNK || type == S_IFSOCK || type == S_IFIFO) ? type : 0;
}

/* Symbolic links (links.c). A path is absolute and normalised, and followed in place. Errors are in errno. */
bool    espix_links_follow(char *p, size_t len, mode_t *type);      /* espix_fs_special() of what is there */
bool    espix_links_follow_parent(char *p, size_t len);     /* all but the last name */
bool    espix_links_walk(const char *from, const char *path, char *out, size_t len);
mode_t  espix_links_type(const char *p);                    /* of p itself */
int     espix_links_make(const lower_t *l, const char *target, const char *p);
ssize_t espix_links_read(const char *p, char *buf, size_t len);
/* A Unix socket's name or a named pipe, and the number behind it. */
int     espix_links_mknod(const lower_t *l, const char *p, mode_t mode, uint64_t *id);
int     espix_links_id(const char *p, uint64_t *id);

/* The locks on a file in use (locks.c), with its mount entered: `start` to `end`, the last byte, for `owner`. */
int  espix_locks_set(node_t *n, const espix_fs_lock_t *l, const void *owner, int64_t start, int64_t end,
                     TaskHandle_t waiter);      /* -EAGAIN with a waiter: it will be notified, or calls the next */
void espix_locks_unwait(TaskHandle_t task);
void espix_locks_test(const node_t *n, espix_fs_lock_t *l, const void *owner, int64_t start, int64_t end);
void espix_locks_drop(node_t *n, const void *owner);    /* NULL: everyone's */
int  espix_locks_count(void);

/* The files of /run (mem.c): a node takes one's pages as it is opened, gives them back at its last close, and says when it has written. */
esp_err_t espix_mem_mount(void);
void espix_mem_take(node_t *n);
void espix_mem_give(node_t *n);
void espix_mem_wrote(const node_t *n);

/* A mapped file's pages (pages.c), with its mount entered. Errors are in errno. */
void    *espix_pages_get(const lower_t *l, node_t *n, uint64_t off, size_t len, bool write);    /* see espix_fs_page() */
void     espix_pages_put(const lower_t *l, node_t *n, uint64_t off);
void     espix_pages_trim(const lower_t *l, node_t *n);     /* those no mapping holds, written back and freed */
void     espix_pages_drop(node_t *n);                       /* all, as they are */
bool     espix_pages_flush(const lower_t *l, node_t *n, uint64_t off, uint64_t len);
/* What is mapped at `at`, or NULL; *run is cut to where the answer changes. */
uint8_t *espix_pages_at(const node_t *n, off_t at, size_t *run);
/* A write to a file in memory: what was taken, or -1. */
ssize_t  espix_pages_put_at(node_t *n, const void *src, size_t size, off_t at);
size_t   espix_pages_room(void);                            /* what files in memory may still take */
void     espix_pages_wrote(node_t *n, const void *src, size_t size, off_t at);
void     espix_pages_cut(node_t *n, off_t len, bool let_go);     /* zero past the file's new end, or free what no mapping holds */
