/*
 * Who is asking, and may they.
 *
 * This is the seam that did not exist until espix owned the root VFS. Before,
 * an app's fopen() went libc -> ESP-IDF's VFS -> joltwallet's littlefs port
 * without a line of espix code on the path, so there was nowhere to ask the
 * question. Checking inside `cat` instead would have been a boundary you step
 * around by running a program.
 *
 * Finding the subject, in order:
 *
 *   1. A task that has raised privilege. espix_auth reaching /etc/passwd, and
 *      nothing else; see espix_fs_priv_begin().
 *   2. A process, whose credentials were copied from its session at spawn.
 *      Copied, not followed: a backgrounded process outlives the command that
 *      started it, and the session lives on that command's stack.
 *   3. The task's current session, which covers builtins -- `cat`, `rm` and the
 *      rest run in the session task, so without this a shell user would be
 *      unchecked and the mode bits would be advice rather than policy.
 *   4. Nothing: espix itself. SNTP, the WiFi driver, an SSH connection task
 *      before it has a session. Those are the kernel and are allowed, which is
 *      also what stops boot failing to read its own configuration.
 *
 * What is deliberately not checked: search permission on every intermediate
 * directory. Unix requires `x` on each component of a path; espix checks the
 * final one, and the parent for anything that creates or removes a name. A full
 * walk costs a stat per component on every file operation in the system, and
 * mode_from_rule() already pays an open-and-read per rule-derived file. The gap
 * is written down in docs/KNOWN-ISSUES.md rather than left to be discovered:
 * a directory whose mode says 0700 does not hide what is underneath it from
 * someone who knows the full path.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_shell.h"

#include "espix_fs_priv.h"

#define TAG "fs"

void espix_fs_priv_begin(void)
{
    const uintptr_t depth = (uintptr_t)pvTaskGetThreadLocalStoragePointer(
        NULL, ESPIX_TLS_FSPRIV_IDX);
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_FSPRIV_IDX,
                                      (void *)(depth + 1));
}

void espix_fs_priv_end(void)
{
    const uintptr_t depth = (uintptr_t)pvTaskGetThreadLocalStoragePointer(
        NULL, ESPIX_TLS_FSPRIV_IDX);
    if (depth > 0) {
        vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_FSPRIV_IDX,
                                          (void *)(depth - 1));
    }
}

static bool privileged(void)
{
    return pvTaskGetThreadLocalStoragePointer(NULL, ESPIX_TLS_FSPRIV_IDX) != NULL;
}

bool espix_fs_root_permits(const char *abs_path)
{
    if (abs_path == NULL) {
        return true;            /* not a path question; let the caller fail */
    }

    /*
     * Raised callers are exempt on the same terms they are exempt from the
     * permission check: this is espix reaching a file of its own -- /etc/passwd,
     * or the ELF magic the mode rule sniffs -- and which process happened to
     * trigger it says nothing about whether espix may read it.
     */
    if (privileged()) {
        return true;
    }

    const char *const root = espix_proc_root();

    if (root[0] == '\0') {
        return true;            /* unconfined, which is nearly everything */
    }
    return espix_fs_within(abs_path, root);
}

static const char *op_name(espix_fs_access_t op)
{
    switch (op) {
    case ESPIX_FS_ACCESS_OPEN:     return "open";
    case ESPIX_FS_ACCESS_OPENDIR:  return "opendir";
    case ESPIX_FS_ACCESS_UNLINK:   return "unlink";
    case ESPIX_FS_ACCESS_RENAME:   return "rename";
    case ESPIX_FS_ACCESS_MKDIR:    return "mkdir";
    case ESPIX_FS_ACCESS_RMDIR:    return "rmdir";
    case ESPIX_FS_ACCESS_TRUNCATE: return "truncate";
    }
    return "?";
}

/*
 * The caller's identity, or false if there is nobody to hold to account.
 *
 * A set of groups rather than one, because that is the only way two accounts
 * can share access to a file: the primary gid alone could never say anything
 * the uid did not already.
 */
typedef struct {
    uint16_t uid;
    uint16_t gid;
    uint16_t groups[ESPIX_NGROUPS_MAX];
    uint8_t  ngroups;
} subject_t;

/*
 * A caller that is not the task it runs in. The NFS server has no session of
 * its own and has to answer as the client on the other end -- including for a
 * permission check, which is the whole point of root_squash. Cross-task rather
 * than per-task because there is one daemon and it serves one request at a
 * time; see espix_fs_act_as().
 */
static bool     s_act_as;
static uint16_t s_act_uid, s_act_gid;

void espix_fs_act_as(uint16_t uid, uint16_t gid)
{
    s_act_as  = true;
    s_act_uid = uid;
    s_act_gid = gid;
}

void espix_fs_act_as_none(void)
{
    s_act_as = false;
}

static bool subject(subject_t *out)
{
    memset(out, 0, sizeof(*out));

    if (s_act_as) {
        /*
         * No supplementary groups: an AUTH_SYS call carries its own and nothing
         * reads them yet, so a group-only permission is one this cannot grant.
         */
        out->uid = s_act_uid;
        out->gid = s_act_gid;
        return true;
    }

    if (espix_proc_cred_of_task(xTaskGetCurrentTaskHandle(), &out->uid,
                                &out->gid, out->groups, &out->ngroups)) {
        return true;
    }

    const espix_session_t *s = espix_shell_current();
    if (s != NULL) {
        out->uid     = s->uid;
        out->gid     = s->gid;
        out->ngroups = s->ngroups;
        for (uint8_t i = 0; i < s->ngroups; i++) {
            out->groups[i] = s->groups[i];
        }
        return true;
    }

    return false;
}

/* Does the caller hold `gid`, primary or supplementary? */
static bool holds_group(const subject_t *who, uint16_t gid)
{
    if (who->gid == gid) {
        return true;
    }
    for (uint8_t i = 0; i < who->ngroups; i++) {
        if (who->groups[i] == gid) {
            return true;
        }
    }
    return false;
}

/*
 * Which triad applies, and whether it carries the bits in `want`.
 *
 * `want` is in owner-triad terms (S_IRUSR, S_IWUSR, S_IXUSR); the shift picks
 * the group or other copy of the same three bits. Owner beats group beats
 * other, and the first match is final -- a file whose mode is 0077 is
 * unreadable *to its owner*, which is Unix behaviour and surprises people, but
 * is what "the owner triad applies to the owner" means.
 */
static bool permitted(mode_t mode, uint16_t f_uid, uint16_t f_gid,
                      const subject_t *who, mode_t want)
{
    int shift;

    if (who->uid == f_uid) {
        shift = 0;
    } else if (holds_group(who, f_gid)) {
        shift = 3;
    } else {
        shift = 6;
    }

    return (mode & (want >> shift)) == (want >> shift);
}

/* The directory holding `abs_path`, or "/" for a path directly in the root. */
static void parent_of(const char *abs_path, char *out, size_t len)
{
    strlcpy(out, abs_path, len);

    char *slash = strrchr(out, '/');
    if (slash == NULL || slash == out) {
        strlcpy(out, "/", len);
        return;
    }
    *slash = '\0';
}

/* What stat() already found out, but for a kernel's own, whose owner is root whoever stat() names. */
static void mode_owner(const char *abs_path, const struct stat *st, mode_t *mode, uint16_t *uid, uint16_t *gid)
{
    if (espix_fs_is_kernel(st)) {
        espix_fs_mode_owner(abs_path, st, mode, uid, gid);
        return;
    }
    *mode = st->st_mode & ESPIX_MODE_BITS;
    *uid  = (uint16_t)st->st_uid;
    *gid  = (uint16_t)st->st_gid;
}

/* Does `uid` hold `want` on `abs_path`? */
static bool may(const char *abs_path, const subject_t *who, mode_t want)
{
    struct stat st;
    if (stat(abs_path, &st) != 0) {
        /*
         * Nothing there to have a mode. Let the operation proceed and fail on
         * its own terms -- reporting EACCES for a path that does not exist
         * would tell a caller which paths exist, one probe at a time.
         */
        return true;
    }

    mode_t   f_mode = 0;
    uint16_t f_uid  = 0;
    uint16_t f_gid  = 0;
    mode_owner(abs_path, &st, &f_mode, &f_uid, &f_gid);

    return permitted(f_mode, f_uid, f_gid, who, want);
}

/* access(2): 0, or an errno. Root may do all but run what nobody may. */
int espix_fs_may(const char *abs_path, int want)
{
    struct stat st;
    if (stat(abs_path, &st) != 0) {
        return errno;
    }

    subject_t who;
    if (privileged() || !subject(&who)) {
        return 0;
    }

    mode_t   f_mode = 0;
    uint16_t f_uid  = 0;
    uint16_t f_gid  = 0;
    mode_owner(abs_path, &st, &f_mode, &f_uid, &f_gid);

    if (who.uid == 0) {
        return ((want & X_OK) && S_ISREG(st.st_mode) && !(f_mode & 0111)) ? EACCES : 0;
    }
    return permitted(f_mode, f_uid, f_gid, &who, (mode_t)(want & (R_OK | W_OK | X_OK)) << 6) ? 0 : EACCES;
}

/*
 * The extra rule a sticky directory adds: write permission on it lets you add
 * names, but you may only remove one whose file you own.
 *
 * This is what makes a 1777 /tmp shareable rather than a free-for-all -- without
 * it, "everyone may write the directory" means everyone may delete everyone
 * else's files. Owning the directory itself is also enough, which is how root
 * clears /tmp.
 */
static bool sticky_permits(const char *parent, const char *abs_path,
                           uint16_t uid)
{
    struct stat pst;
    if (stat(parent, &pst) != 0) {
        return true;
    }
    mode_t   d_mode = 0;
    uint16_t d_uid  = 0;
    uint16_t d_gid  = 0;
    mode_owner(parent, &pst, &d_mode, &d_uid, &d_gid);
    if ((d_mode & S_ISVTX) == 0) {
        return true;            /* not sticky; the directory check was enough */
    }
    if (uid == d_uid) {
        return true;
    }

    struct stat st;
    if (stat(abs_path, &st) != 0) {
        return true;            /* nothing there; let it fail on its own terms */
    }

    mode_t   f_mode = 0;
    uint16_t f_uid = 0, f_gid = 0;
    mode_owner(abs_path, &st, &f_mode, &f_uid, &f_gid);

    return uid == f_uid;
}

int espix_fs_admin_check(const char *abs_path, bool changing_owner)
{
    subject_t who;

    if (abs_path == NULL) {
        return EINVAL;
    }

    /*
     * The process's root, checked here and not only in the VFS.
     *
     * chmod and chown do not go through the VFS -- that is the whole reason
     * this function exists, and the note below says so -- so resolve()'s root
     * test never sees them. An app calling chmod() reaches espix_fs_chmod()
     * through abi_fs.c, which resolves the path itself; without this a confined
     * process could change the mode of any file it owns anywhere on the device.
     *
     * Before the uid short-circuit rather than after, deliberately. A root is
     * not a permission and does not yield to one: a confined process running as
     * uid 0 is still confined, which is most of why a root is worth having on
     * top of ownership at all.
     *
     * ENOENT rather than EPERM, matching the VFS: outside the root a path does
     * not exist, and saying "denied" would confirm that it does.
     */
    if (!espix_fs_root_permits(abs_path)) {
        return ENOENT;
    }

    if (privileged() || !subject(&who) || who.uid == 0) {
        return 0;
    }
    if (changing_owner) {
        /*
         * Giving a file away is not the owner's to do. Unix restricts it to
         * root because otherwise anyone can escape a quota, or plant a file
         * under someone else's name.
         */
        return EPERM;
    }

    uint16_t f_uid = 0;
    uint16_t f_gid = 0;
    espix_fs_owner(abs_path, NULL, &f_uid, &f_gid);

    return (who.uid == f_uid) ? 0 : EPERM;
}

void espix_fs_claim(const char *abs_path, mode_t mode)
{
    subject_t who;

    /* espix creating something of its own leaves it to the boot pass (espix_fs_stamp_missing()). */
    if (abs_path == NULL || privileged() || !subject(&who)) {
        return;
    }

    /* The creator's mode through its umask, as open(2) and mkdir(2) apply it. */
    const mode_t want = mode & ESPIX_MODE_BITS & ~espix_proc_umask();

    /*
     * On the rootfs every new file is stamped, matching the rule or not: the
     * record is what stat() reads instead of opening the file. Writing it while
     * the file is open is safe (UPSTREAM.md, littlefs#1076). A filesystem with
     * modes of its own (ext) is asked only when they differ.
     */
    if (espix_vfs_metadata(abs_path) != ESPIX_FS_META_ESPIX) {
        struct stat st;
        if (stat(abs_path, &st) != 0) {
            return;
        }
        mode_t   cur_mode = 0;
        uint16_t cur_uid  = 0;
        uint16_t cur_gid  = 0;
        mode_owner(abs_path, &st, &cur_mode, &cur_uid, &cur_gid);
        if (cur_uid == who.uid && cur_gid == who.gid && want == cur_mode) {
            return;
        }
    }

    /*
     * Raised over the call: this is espix stamping a file on the creator's
     * behalf, not the creator asking to own something, and espix_fs_chown()
     * now refuses the latter to anyone but root.
     */
    espix_fs_priv_begin();
    (void)espix_fs_stamp(abs_path, want, who.uid, who.gid);
    espix_fs_priv_end();
}

int espix_fs_access_check(const char *abs_path, espix_fs_access_t op, int flags)
{
    if (abs_path == NULL) {
        return EINVAL;
    }

    if (privileged()) {
        return 0;
    }

    subject_t who;
    if (!subject(&who)) {
        return 0;               /* espix itself */
    }
    if (who.uid == 0) {
        return 0;               /* root is not asked */
    }

    /*
     * Creating and removing a name is permission on the *directory*, not on the
     * file: it is the directory's list being edited. Getting this backwards is
     * the classic mistake -- it would let anyone delete a file they cannot
     * write, or refuse to let a directory's owner remove a file they do not own.
     */
    bool   on_parent = false;
    mode_t want;

    switch (op) {
    case ESPIX_FS_ACCESS_OPEN:
        want = (flags & (O_WRONLY | O_RDWR | O_APPEND | O_TRUNC)) ? S_IWUSR
                                                                  : S_IRUSR;
        if (flags & O_CREAT) {
            /* Only a create needs the directory; opening what is already there
             * does not. Checked below on the file itself as well, which is
             * harmless when it does not yet exist. */
            char parent[ESPIX_PATH_MAX];
            parent_of(abs_path, parent, sizeof(parent));

            struct stat st;
            if (stat(abs_path, &st) != 0 &&
                !may(parent, &who, S_IWUSR | S_IXUSR)) {
                goto denied;
            }
        }
        break;

    case ESPIX_FS_ACCESS_OPENDIR: {
        struct stat st;
        if (stat(abs_path, &st) == 0 && !S_ISDIR(st.st_mode)) {
            return 0;           /* ENOTDIR, whoever asks: the open says so */
        }
        want = S_IRUSR | S_IXUSR;
        break;
    }

    case ESPIX_FS_ACCESS_TRUNCATE:
        want = S_IWUSR;
        break;

    case ESPIX_FS_ACCESS_UNLINK:
    case ESPIX_FS_ACCESS_RENAME:
    case ESPIX_FS_ACCESS_MKDIR:
    case ESPIX_FS_ACCESS_RMDIR:
        want      = S_IWUSR | S_IXUSR;
        on_parent = true;
        break;

    default:
        return 0;
    }

    if (on_parent) {
        char parent[ESPIX_PATH_MAX];
        parent_of(abs_path, parent, sizeof(parent));
        if (!may(parent, &who, want)) {
            goto denied;
        }
        /*
         * mkdir creates a name rather than removing one, so the sticky rule has
         * nothing to say about it -- it restricts *removal*, not addition.
         */
        if (op != ESPIX_FS_ACCESS_MKDIR &&
            !sticky_permits(parent, abs_path, who.uid)) {
            goto denied;
        }
        return 0;
    }

    if (!may(abs_path, &who, want)) {
        goto denied;
    }
    return 0;

denied:
    espix_klog(ESPIX_KLOG_DEBUG, TAG, "uid %u denied %s %s (flags 0x%x)",
               (unsigned)who.uid, op_name(op), abs_path, (unsigned)flags);
    return EACCES;
}
