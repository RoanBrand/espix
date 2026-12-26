/*
 * The working directory, chmod and dup for an app's syscalls (umode_sys.c): the
 * calls IDF's libc answers with stubs (chdir is ENOSYS, getcwd always "/", chmod
 * a no-op that reports success), so espix answers them itself.
 */

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_proc_priv.h"

int espix_abi_chdir(const char *path)
{
    /* Kept without links: a `..` from it is then its own parent. */
    char        real[ESPIX_PATH_MAX];
    struct stat st;
    if (espix_fs_real(path, real, sizeof(real)) != 0 || stat(real, &st) != 0) {
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    if (access(real, X_OK) != 0) {
        return -1;
    }
    if (espix_proc_chdir(real) != ESP_OK) {
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

static int changed(esp_err_t err)
{
    errno = (err == ESP_ERR_NOT_FOUND)   ? ENOENT
          : (err == ESP_ERR_INVALID_ARG) ? EINVAL
          : (err == ESP_ERR_NOT_ALLOWED) ? EPERM : EIO;
    return (err == ESP_OK) ? 0 : -1;
}

int espix_abi_chmod(const char *path, mode_t mode)
{
    char abs[ESPIX_PATH_MAX];
    return (espix_fs_real(path, abs, sizeof(abs)) != 0) ? -1 : changed(espix_fs_chmod(abs, mode & ESPIX_MODE_BITS));
}

int espix_abi_chown(const char *path, uint32_t uid, uint32_t gid, bool follow)
{
    char abs[ESPIX_PATH_MAX];
    if ((uid != UINT32_MAX && uid >= ESPIX_FS_KEEP_ID) || (gid != UINT32_MAX && gid >= ESPIX_FS_KEEP_ID)) {
        errno = EINVAL;
        return -1;
    }
    if ((follow ? espix_fs_real : espix_fs_real_parent)(path, abs, sizeof(abs)) != 0) {
        return -1;
    }
    return changed(espix_fs_lchown(abs, (uid == UINT32_MAX) ? ESPIX_FS_KEEP_ID : (uint16_t)uid,
                                   (gid == UINT32_MAX) ? ESPIX_FS_KEEP_ID : (uint16_t)gid));
}

char *espix_abi_getcwd(char *buf, size_t size)
{
    const char *cwd = espix_proc_cwd();
    const size_t need = strlen(cwd) + 1;

    /*
     * POSIX also allows buf == NULL to mean "allocate one", which glibc
     * supports and not every libc does. Refusing it rather than half-supporting it:
     * an app that wants that can pass a buffer.
     */
    if (buf == NULL) {
        errno = EINVAL;
        return NULL;
    }
    if (size < need) {
        errno = ERANGE;
        return NULL;
    }

    memcpy(buf, cwd, need);
    return buf;
}

/* dup() for the syscall layer: a pipe end, or a second descriptor carrying the same key (vfs.c). */
int espix_abi_dup(int fd)
{
    return espix_pipe_is(fd) ? espix_pipe_dup(fd) : espix_fs_dup_fd(fd);
}
