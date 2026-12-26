/*
 * Symbolic links: followed as a path is resolved, made, and read.
 *
 * On the rootfs a link is a small file that holds its target, with S_IFLNK in the mode attribute espix
 * keeps there; ext has links of its own. FAT has none, and neither have the trees under /dev and /proc.
 *
 * No filesystem below follows a link itself, so a lookup through one fails. A path that is there and is
 * no link is therefore done after one look at it; only for others is the deepest part that does exist
 * looked at, and only when that is a link the path taken by component.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_littlefs.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_vfs_priv.h"

#define LINKS_MAX 40        /* in one path, as Linux has it */

typedef struct {
    char out[ESPIX_PATH_MAX];           /* followed so far, without a trailing slash; empty is the root */
    char rest[2 * ESPIX_PATH_MAX];      /* what is still to come */
    char target[ESPIX_PATH_MAX];
} walk_t;

static bool has_links(const char *p)
{
    const lower_t *const l = espix_vfs_mount_of(p);
    return !espix_synth_isdir(p) && !espix_synth_under(p) &&
           (l->metadata == ESPIX_FS_META_ESPIX || (l->meta != NULL && l->meta->readlink != NULL));
}

/*
 * 1 for a link, 0 for anything else that is there, -1 with errno. On the rootfs the mode attribute alone
 * answers, which every link has: a stat() of a file without one opens it (mode.c), and an open asks this.
 */
static int look(const char *p)
{
    struct stat st;
    int         why;
    uint32_t    gen;

    if (espix_names_get(p, &st, &why, &gen)) {
        errno = why;
        return (why != 0) ? -1 : S_ISLNK(st.st_mode);
    }
    if (espix_vfs_mount_of(p)->metadata != ESPIX_FS_META_ESPIX) {
        return (espix_vfs_lstat(p, &st) != 0) ? -1 : S_ISLNK(st.st_mode);
    }
    espix_fs_posix_attr_t attr;
    espix_proc_nokill_enter();
    const esp_err_t r = esp_littlefs_getattr(ESPIX_FS_ROOT_PARTITION, p, ESPIX_FS_ATTR_POSIX, &attr, sizeof(attr), NULL);
    espix_proc_nokill_leave();
    return (r == ESP_OK) ? S_ISLNK(attr.mode) : (r == ESP_ERR_NOT_FOUND) ? 0 : -1;
}

bool espix_links_is(const char *p)
{
    return has_links(p) && look(p) == 1;
}

/* The target of the link at p, itself followed already. */
static ssize_t target_of(const char *p, char *buf, size_t len)
{
    uint32_t gen;
    if (espix_names_link_get(p, buf, len, &gen)) {
        return (ssize_t)strlen(buf);
    }

    const lower_t *const l = espix_vfs_mount_of(p);
    if (!espix_mount_enter(l)) {
        return -1;
    }
    ssize_t n;
    if (l->metadata == ESPIX_FS_META_ESPIX) {
        const int fd = l->ops->open_p(l->ctx, p, O_RDONLY, 0);
        n = (fd < 0) ? -1 : l->ops->read_p(l->ctx, fd, buf, len - 1);
        if (fd >= 0) {
            (void)l->ops->close_p(l->ctx, fd);
        }
    } else {
        n = l->meta->readlink(l->meta->ctx, p, buf, len - 1);
    }
    espix_mount_leave(l);
    if (n >= 0) {
        buf[n] = '\0';
        espix_names_link_put(p, buf, gen);
    }
    return n;
}

/* `path` from the directory `from`, by component; a link that ends it only with `last` or a slash after it. */
static bool walk(const char *from, const char *path, char *out, size_t len, bool last)
{
    walk_t *const w = heap_caps_malloc_prefer(sizeof(*w), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (w == NULL) {
        errno = ENOMEM;
        return false;
    }
    strlcpy(w->out, (path[0] == '/' || strcmp(from, "/") == 0) ? "" : from, sizeof(w->out));
    int why  = (strlcpy(w->rest, path, sizeof(w->rest)) >= sizeof(w->rest)) ? ENAMETOOLONG : 0;
    int left = LINKS_MAX;

    for (const char *p = w->rest; why == 0; ) {
        p += strspn(p, "/");
        const size_t n = strcspn(p, "/");
        if (n == 0) {
            break;
        }
        const char *const name = p;
        const size_t      at   = strlen(w->out);
        p += n;
        if (n == 1 && name[0] == '.') {
            continue;
        }
        if (n == 2 && name[0] == '.' && name[1] == '.') {
            char *const slash = strrchr(w->out, '/');
            if (slash != NULL) {
                *slash = '\0';
            }
            continue;
        }
        if (at + 1 + n >= sizeof(w->out)) {
            why = ENAMETOOLONG;
            break;
        }
        w->out[at] = '/';
        memcpy(w->out + at + 1, name, n);
        w->out[at + 1 + n] = '\0';

        struct stat st;
        if ((*p == '\0' && !last) || !espix_links_is(w->out)) {
            continue;
        }
        why = (--left < 0) ? ELOOP : espix_fs_search_check(w->out);
        why = (why != 0) ? why : (espix_vfs_lstat(w->out, &st) != 0) ? errno : espix_fs_link_check(w->out, &st);
        const ssize_t t = (why == 0) ? target_of(w->out, w->target, sizeof(w->target)) : 0;
        if (why == 0 && t <= 0) {
            why = (t < 0) ? errno : ENOENT;
        }
        if (why == 0 && (size_t)t + strlen(p) >= sizeof(w->rest)) {
            why = ENAMETOOLONG;
        }
        if (why == 0) {
            memmove(w->rest + t, p, strlen(p) + 1);
            memcpy(w->rest, w->target, (size_t)t);
            p = w->rest;
            w->out[(w->target[0] == '/') ? 0 : at] = '\0';
        }
    }
    if (why == 0 && strlcpy(out, (w->out[0] != '\0') ? w->out : "/", len) >= len) {
        why = ENAMETOOLONG;
    }
    free(w);
    if (why != 0) {
        errno = why;
    }
    return why == 0;
}

/* The links on p, absolute and normalised, followed in place. */
bool espix_links_follow(char *p, size_t len)
{
    if (!has_links(p)) {
        return true;
    }
    int is = look(p);
    if (is >= 0) {
        return is == 0 || (walk("/", p, p, len, true) && espix_links_follow(p, len));
    }
    if (errno != ENOENT && errno != ENOTDIR) {
        return true;            /* the call to come says why */
    }
    for (char *slash = strrchr(p, '/'); slash != NULL && slash != p; ) {
        *slash = '\0';
        struct stat st;
        is = look(p);
        /* LittleFS says so itself; lwext4 has ENOENT for both. */
        const bool file = is == 0 && espix_vfs_mount_of(p)->metadata != ESPIX_FS_META_ESPIX &&
                          espix_vfs_lstat(p, &st) == 0 && !S_ISDIR(st.st_mode);
        char *const up = strrchr(p, '/');
        *slash = '/';
        if (file) {
            errno = ENOTDIR;
            return false;
        }
        if (is >= 0) {
            return is == 0 || (walk("/", p, p, len, true) && espix_links_follow(p, len));
        }
        slash = up;
    }
    return true;
}

/* The same but for the last name, which the call is about. */
bool espix_links_follow_parent(char *p, size_t len)
{
    char *const slash = strrchr(p, '/');
    if (slash == NULL || slash == p) {
        return true;
    }
    char name[ESPIX_PATH_MAX];
    strlcpy(name, slash, sizeof(name));
    *slash = '\0';
    if (!espix_links_follow(p, len)) {
        return false;
    }
    if (strcmp(p, "/") == 0) {
        p[0] = '\0';
    }
    if (strlcat(p, name, len) >= len) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

/* A path with a `..` in it, which leaves the directory a link leads to, not the one the link is in. */
bool espix_links_walk(const char *from, const char *path, char *out, size_t len)
{
    return walk(from, path, out, len, false);
}

int espix_links_make(const lower_t *l, const char *target, const char *p)
{
    uint16_t uid, gid;
    espix_fs_creator(&uid, &gid);

    if (l->metadata != ESPIX_FS_META_ESPIX) {
        if (l->meta == NULL || l->meta->symlink == NULL) {
            errno = EPERM;
            return -1;
        }
        if (!espix_mount_enter(l)) {
            return -1;
        }
        const int r = l->meta->symlink(l->meta->ctx, target, p, uid, gid);
        espix_mount_leave(l);
        return r;
    }

    if (!espix_mount_enter(l)) {
        return -1;
    }
    const size_t n  = strlen(target);
    const int    fd = l->ops->open_p(l->ctx, p, O_WRONLY | O_CREAT | O_EXCL, 0);
    int why = (fd < 0) ? errno : 0;
    if (fd >= 0) {
        const espix_fs_posix_attr_t attr = { .mode = (uint16_t)(S_IFLNK | 0777), .uid = uid, .gid = gid };
        if (esp_littlefs_setattr(ESPIX_FS_ROOT_PARTITION, p, ESPIX_FS_ATTR_POSIX, &attr, sizeof(attr)) != ESP_OK) {
            why = EIO;
        } else if (l->ops->write_p(l->ctx, fd, target, n) != (ssize_t)n) {
            why = (errno != 0) ? errno : ENOSPC;
        }
        if (l->ops->close_p(l->ctx, fd) != 0 && why == 0) {
            why = errno;
        }
        if (why != 0) {
            (void)l->dir->unlink_p(l->ctx, p);
        }
    }
    espix_mount_leave(l);
    errno = why;
    return (why == 0) ? 0 : -1;
}

ssize_t espix_links_read(const char *p, char *buf, size_t len)
{
    struct stat st;
    if (espix_vfs_lstat(p, &st) != 0) {
        return -1;
    }
    if (!S_ISLNK(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    return target_of(p, buf, len);
}
