/*
 * Filesystem commands: ls, cat, cd, pwd, mkdir, rm, cp, mv, touch, df.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include "espix_auth.h"
#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_shell.h"
#include "espix_usb.h"

#define COPY_CHUNK 512

/*
 * cp's own chunk, and a large one. Each write is then one or more whole FAT
 * clusters instead of a sector, which is where the throughput comes from: the
 * same copy at COPY_CHUNK's 512 bytes pays the VFS, FatFs and USB per-call
 * costs once per 512 bytes. It is on the heap because 32 kB does not belong on
 * a task stack; the COPY_CHUNK users below keep their small stack arrays.
 */
#define CP_CHUNK (32 * 1024)

static int cmd_pwd(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    espix_printf(s, "%s\n", s->cwd[0] != '\0' ? s->cwd : "/");
    return 0;
}

static int cmd_cd(espix_session_t *s, int argc, char **argv)
{
    char abs[ESPIX_PATH_MAX];

    /* Bare `cd` goes home, as everywhere else; `/` only for a session that has
     * no home, which is the console. */
    const char *target = (argc > 1)          ? argv[1]
                       : (s->home[0] != '\0') ? s->home
                                              : "/";

    if (!espix_cmd_path(s, target, abs, sizeof(abs))) {
        return 1;
    }

    /* The directory itself, as a process has it, not the link that led there. */
    char        real[ESPIX_PATH_MAX];
    struct stat st;
    const int   why = (espix_fs_real(abs, real, sizeof(real)) != 0 || stat(real, &st) != 0) ? errno
                    : !S_ISDIR(st.st_mode) ? ENOTDIR
                    : (access(real, X_OK) != 0) ? errno : 0;
    if (why != 0) {
        espix_eprintf(s, "cd: %s: %s\n", abs, strerror(why));
        return 1;
    }
    strlcpy(s->cwd, real, sizeof(s->cwd));
    return 0;
}

/*
 * The date column for `ls -l`.
 *
 * LittleFS has stored an mtime on every write all along (it keeps one in a
 * custom attribute); espix simply never read it back until now. Which means
 * files written before the clock was set carry 1970 dates, and that is the
 * truth about them rather than a rendering bug -- see `timedatectl`.
 *
 * Recent files get "Aug 31 16:05" and older ones "Aug 31  2025", the same
 * six-month switch coreutils makes, because a time of day is what you want for
 * something touched today and a year for something that was not.
 */
static void ls_time(char *out, size_t len, time_t t)
{
    const time_t now = time(NULL);
    struct tm    tm;

    /*
     * A file with no mtime attribute at all -- everything in the flashed rootfs
     * image, because the image builder writes none. esp_littlefs reports that
     * as -1, which rendered as "Dec 31 1969" and read like a bug rather than
     * like the absence it is.
     */
    if (t <= 0) {
        strlcpy(out, "-", len);
        return;
    }

    localtime_r(&t, &tm);

    const bool recent = (t <= now) && (now - t < 180L * 24 * 3600);
    strftime(out, len, recent ? "%b %e %H:%M" : "%b %e  %Y", &tm);
}

/*
 * The size column, plain or -h.
 *
 * The formatting itself lives in espix_cmd_size(), beside every other command's
 * shared helpers, because `lsblk` reports sizes too and two implementations of
 * "1.5M" drift.
 */
/*
 * Sizes arrive here as uint64_t, not off_t: off_t is 32 bits on this target, and
 * a 6GB volume formatted through one reports its low 32 bits -- 6.0G came out as
 * 2.0G in `df -h` until this changed. Callers with an off_t convert implicitly.
 */
static void ls_size(char *out, size_t len, uint64_t bytes, bool human)
{
    espix_cmd_size(out, len, bytes, human);
}

/*
 * One directory entry, held rather than printed, because sorting needs the
 * whole directory before any of it can be shown.
 *
 * The name is strdup'd rather than a fixed array: `struct dirent` carries
 * d_name[256] while LittleFS caps a name at 64, so an inline copy would spend
 * four times what the names actually cost. Same reasoning as the override table
 * in espix_fs/mode.c.
 */
typedef struct {
    char  *name;
    time_t mtime;
    off_t  size;
    mode_t mode;
    uint16_t uid;
    uint16_t gid;
    bool   is_dir;
    bool   statted;    /* false renders the ?????????? row */
} ls_entry_t;

/*
 * The name for `id`, or the number when nothing claims it.
 *
 * `is_group` picks which file to look in. It matters: a gid and a uid are
 * different namespaces, and resolving a group through the account table was
 * only ever right while every gid equalled its uid.
 */
static void ls_id_name(uint16_t id, bool is_group, char *out, size_t len)
{
    const bool named = is_group ? espix_auth_group_name(id, out, len)
                                : espix_auth_name_for_uid(id, out, len);
    if (!named) {
        snprintf(out, len, "%u", (unsigned)id);
    }
}

/*
 * The four variable-width columns of a long listing, for one entry.
 *
 * One function because the listing is measured before it is printed and the
 * two passes must agree exactly: a column measured from one rendering and
 * filled from another is a misalignment waiting for the first entry where they
 * differ.
 *
 * An unstatted entry answers "-" in all four rather than being special-cased at
 * the call sites. It has no owner, size or date to report, and "-" is what the
 * listing already showed for a directory's size.
 */
static void ls_cols(const ls_entry_t *e, bool human,
                    char *owner, size_t owner_len,
                    char *group, size_t group_len,
                    char *size,  size_t size_len,
                    char *when,  size_t when_len)
{
    if (!e->statted) {
        strlcpy(owner, "-", owner_len);
        strlcpy(group, "-", group_len);
        strlcpy(size,  "-", size_len);
        strlcpy(when,  "-", when_len);
        return;
    }

    ls_id_name(e->uid, false, owner, owner_len);
    ls_id_name(e->gid, true,  group, group_len);
    ls_time(when, when_len, e->mtime);

    /* A directory's size is whatever littlefs spends on the entry itself, which
     * is not what anyone reading `ls -l` is asking about. */
    if (e->is_dir) {
        strlcpy(size, "-", size_len);
    } else {
        ls_size(size, size_len, e->size, human);
    }
}

/* Grow a column to fit `text`. */
static void ls_widen(int *width, const char *text)
{
    const int n = (int)strlen(text);

    if (n > *width) {
        *width = n;
    }
}

/* Ceiling on entries held at once. Said out loud when reached rather than
 * dropped quietly -- `ps` silently losing its ninth process is already a
 * known issue and is not worth repeating here. */
#define LS_ENTRIES_MAX 512

/*
 * Two comparators rather than one that reads the flags, and -r reverses the
 * sorted array instead of inverting the comparison.
 *
 * qsort() passes no context, so a flag-aware comparator needs file-scope state
 * -- and the console and an SSH session can both be inside `ls` at once, which
 * makes that a data race. qsort_r() would solve it and is not dependably in
 * picolibc. Two context-free comparators and a reverse loop need neither.
 */
static int ls_cmp_name(const void *a, const void *b)
{
    return strcmp(((const ls_entry_t *)a)->name, ((const ls_entry_t *)b)->name);
}

static int ls_cmp_mtime(const void *a, const void *b)
{
    const ls_entry_t *x = a;
    const ls_entry_t *y = b;

    if (x->mtime != y->mtime) {
        return (y->mtime > x->mtime) ? 1 : -1;      /* newest first */
    }
    return strcmp(x->name, y->name);                /* stable, and readable */
}

typedef struct {
    bool long_form;
    bool all;
    bool human;
    bool by_time;
    bool reverse;
    bool dir_itself;
} ls_flags_t;

#define LS_USAGE "usage: ls [-1adhiltr] [path]...\n"

/*
 * Flags, bundled ("-lah") or separate, in any order. Anything that is not a
 * flag is the path.
 *
 * An unknown letter is an error rather than a path. It used to be the latter:
 * every argument except "-l" was taken as the operand, so `ls -z` reported
 * "no such file or directory: /-z" and left you looking at the filesystem.
 */
static bool ls_parse(espix_session_t *s, int argc, char **argv,
                     ls_flags_t *f, const char **targets, int *ntargets)
{
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || argv[i][1] == '\0') {
            targets[(*ntargets)++] = argv[i];
            continue;
        }

        for (const char *p = argv[i] + 1; *p != '\0'; p++) {
            switch (*p) {
            /* The entry itself, not its contents: how a mount point is inspected. */
            case 'd': f->dir_itself = true; break;
            case 'l': f->long_form = true; break;
            case 'a': f->all       = true; break;
            case 'h': f->human     = true; break;
            case 't': f->by_time   = true; break;
            case 'r': f->reverse   = true; break;

            /* Already the only behaviour: output is one entry per line, and
             * there is no terminal width in espix_session_t to columnate
             * against. Accepted so a script that says -1 works. */
            case '1': break;

            default:
                espix_eprintf(s, "ls: unknown option '-%c'\n" LS_USAGE, *p);
                return false;
            }
        }
    }
    return true;
}

/* One more entry, with its stat when the listing needs one. */
static bool ls_push(ls_entry_t **ents, size_t *count, size_t *cap,
                    const char *name, const char *path, bool need_stat)
{
    if (*count == *cap) {
        const size_t want  = (*cap == 0) ? 16 : *cap * 2;
        ls_entry_t  *grown = realloc(*ents, want * sizeof(**ents));
        if (grown == NULL) {
            return false;
        }
        *ents = grown;
        *cap  = want;
    }
    ls_entry_t *e = &(*ents)[*count];
    memset(e, 0, sizeof(*e));
    e->name = strdup(name);
    if (e->name == NULL) {
        return false;
    }
    e->is_dir = true;
    (*count)++;

    struct stat st;
    if (need_stat && espix_fs_lstat(path, &st) == 0) {
        e->statted = true;
        e->mtime   = st.st_mtime;
        e->size    = st.st_size;
        e->is_dir  = S_ISDIR(st.st_mode);
        e->mode    = st.st_mode;
        e->uid = (uint16_t)st.st_uid;   /* stat() fills the owner from the same record */
        e->gid = (uint16_t)st.st_gid;
    }
    return true;
}

/* " -> target" for a link, "" for anything else. */
static const char *ls_target(const char *path, mode_t mode, char *buf, size_t len)
{
    char to[ESPIX_PATH_MAX];
    buf[0] = '\0';
    if (S_ISLNK(mode) && espix_fs_readlink(path, to, sizeof(to)) >= 0) {
        snprintf(buf, len, " -> %s", to);
    }
    return buf;
}

static int ls_one(espix_session_t *s, ls_flags_t f, const char *target_arg)
{
    char abs[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, target_arg, abs, sizeof(abs))) {
        return 1;
    }

    /* A link is listed as itself in the long form, or when it leads nowhere. */
    struct stat st;
    if ((f.long_form || f.dir_itself || stat(abs, &st) != 0) && espix_fs_lstat(abs, &st) != 0) {
        espix_eprintf(s, "ls: %s: no such file or directory\n", abs);
        return 1;
    }

    /* A plain file argument, or any directory with -d, just describes itself.
     *
     * With owner and group, which this form used to leave out -- so `ls -l
     * /etc/passwd` and `ls -l /etc` described the same file differently, and
     * the one you reach for when you care about a single file was the one
     * missing who owns it. Widths are the strings' own here: there is one row,
     * so there is nothing to line it up against. */
    if (!S_ISDIR(st.st_mode) || f.dir_itself) {
        if (f.long_form) {
            char when[20];
            char perms[11];
            char size[16];
            char owner[ESPIX_USER_MAX];
            char group[ESPIX_USER_MAX];
            char target[ESPIX_PATH_MAX + 4];
            uint16_t uid = 0;
            uint16_t gid = 0;

            uid = (uint16_t)st.st_uid;
            gid = (uint16_t)st.st_gid;
            ls_id_name(uid, false, owner, sizeof(owner));
            ls_id_name(gid, true,  group, sizeof(group));
            ls_time(when, sizeof(when), st.st_mtime);
            ls_size(size, sizeof(size), st.st_size, f.human);
            /* st.st_mode, not espix_fs_mode(): vfs_stat() has already folded
             * the rule's permission bits in, and espix_fs_mode() answers the
             * permissions alone -- passing it here would drop S_ISCHR and draw
             * every device as an ordinary file.
             *
             * S_ISDIR rather than false: the type character is the caller's to
             * say, because a listing already knows it and should not pay a stat
             * for it -- but this path *has* the stat, and passing false drew every
             * directory as an ordinary file. `ls -ld /tmp` said `-rwxrwxrwt`. */
            espix_fs_mode_str(st.st_mode, S_ISDIR(st.st_mode), perms, sizeof(perms));
            espix_printf(s, "%s %s %s %s %s %s%s\n",
                         perms, owner, group, size, when, abs, ls_target(abs, st.st_mode, target, sizeof(target)));
        } else {
            espix_printf(s, "%s\n", abs);
        }
        return 0;
    }

    DIR *dir = opendir(abs);
    if (dir == NULL) {
        espix_eprintf(s, "ls: %s: %s\n", abs, strerror(errno));
        return 1;
    }

    /*
     * A stat costs a metadata read, and it is where the mode comes from too --
     * espix's VFS fills st_mode in, so there is nothing extra to ask. Skipped
     * entirely for a plain listing of names; -t needs the mtime to sort on even
     * without -l.
     */
    const bool need_stat = f.long_form || f.by_time;

    ls_entry_t          *ents      = NULL;
    size_t               count     = 0;
    size_t               cap       = 0;
    bool                 truncated = false;
    int                  read_errno = 0;
    const struct dirent *ent;

    /*
     * "." and ".." come from here, not from the filesystem: littlefs's readdir
     * never returns them, FAT's and ext's do, so theirs are skipped.
     *
     * `errno` has to be cleared immediately before every readdir, because
     * readdir answers NULL both for "no more entries" and for an error and
     * leaves errno alone in the first case. Only a value written by the readdir
     * that just returned NULL means anything.
     *
     * This is not hypothetical: a directory walk over USB fails with FR_DISK_ERR
     * when a sector cannot be read (dir_read -> move_window, ff.c:2349), and IDF
     * passes that out as errno (vfs_fat.c:1131). Without this the listing stopped
     * early and said "13 entries", which reads as a directory that holds 13
     * things rather than as a listing that was cut off.
     */
    while (1) {
        /*
         * Last thing before readdir, with nothing after it that can fail. The
         * per-entry stat() further down sets errno in the ordinary course of a
         * *successful* listing -- a lookup that misses a probe and then answers
         * from the rule leaves ENOENT behind -- so a reset placed any earlier is
         * overwritten by the next iteration's own work. Measured, not reasoned:
         * with the reset after the NULL check instead, `ls -l /` reported
         * "stopped after 8 entries: No data" on a walk that had not failed.
         */
        errno = 0;
        ent = readdir(dir);
        if (ent == NULL) {
            read_errno = errno;
            break;
        }

        if ((!f.all && ent->d_name[0] == '.') ||
            strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (count == LS_ENTRIES_MAX) {
            truncated = true;
            break;
        }

        if (count == cap) {
            const size_t want  = (cap == 0) ? 16 : cap * 2;
            ls_entry_t  *grown = realloc(ents, want * sizeof(*ents));

            if (grown == NULL) {
                truncated = true;
                break;
            }
            ents = grown;
            cap  = want;
        }

        ls_entry_t *e = &ents[count];
        memset(e, 0, sizeof(*e));

        e->name = strdup(ent->d_name);
        if (e->name == NULL) {
            truncated = true;
            break;
        }
        e->is_dir = (ent->d_type == DT_DIR);
        count++;

        if (!need_stat) {
            continue;
        }

        char        child[ESPIX_PATH_MAX];
        struct stat cst;

        if (snprintf(child, sizeof(child), "%s/%s",
                     (strcmp(abs, "/") == 0) ? "" : abs, ent->d_name)
                < (int)sizeof(child)
            && espix_fs_lstat(child, &cst) == 0) {
            e->statted = true;
            e->mtime   = cst.st_mtime;
            e->size    = cst.st_size;
            e->is_dir  = S_ISDIR(cst.st_mode);

            e->mode = cst.st_mode;
            e->uid = (uint16_t)cst.st_uid;
            e->gid = (uint16_t)cst.st_gid;
        }
    }

    closedir(dir);

    if (f.all && !truncated) {
        char parent[ESPIX_PATH_MAX];
        strlcpy(parent, abs, sizeof(parent));
        char *slash = strrchr(parent, '/');
        if (slash != NULL) {
            slash[slash == parent ? 1 : 0] = '\0';
        }
        truncated = !ls_push(&ents, &count, &cap, ".", abs, need_stat) ||
                    !ls_push(&ents, &count, &cap, "..", parent, need_stat);
    }

    qsort(ents, count, sizeof(*ents),
          f.by_time ? ls_cmp_mtime : ls_cmp_name);

    if (f.reverse && count > 0) {
        for (size_t i = 0, j = count - 1; i < j; i++, j--) {
            const ls_entry_t tmp = ents[i];
            ents[i] = ents[j];
            ents[j] = tmp;
        }
    }

    /*
     * Column widths measured from the listing, then one pass to print it.
     *
     * They used to be fixed -- owner and group padded to ESPIX_USER_MAX
     * whatever they held, size to 8 when the widest entry was two digits, and
     * two spaces between several columns. On a directory of root-owned files
     * that is a third of the line spent on padding, and it is worst exactly
     * where there is least to say: a subdirectory prints "-" for both size and
     * date, right-aligned in eight and twelve columns, so the eye has to cross
     * a blank gap to reach the name.
     *
     * The old comment justified the fixed width as keeping columns aligned
     * "whether an id resolves to a name or prints as a number". Measuring does
     * that better -- it aligns on what is there rather than on what espix
     * allows -- and it is what ls has always done.
     *
     * ls_cols() is called twice per entry, once to measure and once to print,
     * rather than caching four strings per entry. The entry array is already
     * the memory ceiling here (LS_ENTRIES_MAX), and formatting a size and a
     * date twice is cheaper than carrying 50 bytes an entry to avoid it.
     */
    int w_owner = 1;
    int w_group = 1;
    int w_size  = 1;
    int w_when  = 1;

    if (f.long_form) {
        for (size_t i = 0; i < count; i++) {
            char owner[ESPIX_USER_MAX];
            char group[ESPIX_USER_MAX];
            char size[16];
            char when[20];

            ls_cols(&ents[i], f.human, owner, sizeof(owner), group,
                    sizeof(group), size, sizeof(size), when, sizeof(when));

            ls_widen(&w_owner, owner);
            ls_widen(&w_group, group);
            ls_widen(&w_size,  size);
            ls_widen(&w_when,  when);
        }
    }

    for (size_t i = 0; i < count; i++) {
        const ls_entry_t *e = &ents[i];

        if (!f.long_form) {
            espix_printf(s, "%s\n", e->name);
            continue;
        }

        char owner[ESPIX_USER_MAX];
        char group[ESPIX_USER_MAX];
        char size[16];
        char when[20];
        char perms[11];

        ls_cols(e, f.human, owner, sizeof(owner), group, sizeof(group),
                size, sizeof(size), when, sizeof(when));

        if (e->statted) {
            espix_fs_mode_str(e->mode, e->is_dir, perms, sizeof(perms));
        } else {
            strlcpy(perms, "??????????", sizeof(perms));
        }

        char path[ESPIX_PATH_MAX], target[ESPIX_PATH_MAX + 4];
        snprintf(path, sizeof(path), "%s/%s", (strcmp(abs, "/") == 0) ? "" : abs, e->name);
        espix_printf(s, "%s %-*s %-*s %*s %*s %s%s\n",
                     perms, w_owner, owner, w_group, group,
                     w_size, size, w_when, when,
                     e->name, (e->statted && e->is_dir) ? "/" : ls_target(path, e->mode, target, sizeof(target)));
    }

    for (size_t i = 0; i < count; i++) {
        free(ents[i].name);
    }
    free(ents);

    if (read_errno != 0) {
        /* ENOSYS is what a lower filesystem with no readdir at all answers (see
         * vfs_readdir), which is a build fact rather than a read failure -- the
         * directory is still complete as far as anything can tell. Anything else
         * came from the read itself, and the count below is then a count of what
         * *could* be read rather than of what is there. */
        if (read_errno != ENOSYS) {
            espix_eprintf(s, "ls: %s: stopped after %u entries: %s\n",
                          abs, (unsigned)count, strerror(read_errno));
        }
    } else if (truncated) {
        espix_eprintf(s, "ls: stopped at %u entries\n", (unsigned)count);
    }
    if (f.long_form) {
        espix_printf(s, "%u entr%s\n",
                     (unsigned)count, count == 1 ? "y" : "ies");
    }
    return 0;
}

/* Each operand in turn, a directory under its name when there are several, as ls(1). */
static int cmd_ls(espix_session_t *s, int argc, char **argv)
{
    ls_flags_t  f = { 0 };
    const char *targets[argc > 1 ? argc : 1];
    int         n = 0;

    if (!ls_parse(s, argc, argv, &f, targets, &n)) {
        return 1;
    }
    if (n == 0) {
        return ls_one(s, f, NULL);
    }

    int rc = 0;
    for (int i = 0; i < n; i++) {
        char        abs[ESPIX_PATH_MAX];
        struct stat st;
        if (n > 1 && !f.dir_itself && espix_cmd_path(s, targets[i], abs, sizeof(abs)) &&
            stat(abs, &st) == 0 && S_ISDIR(st.st_mode)) {
            espix_printf(s, "%s%s:\n", i > 0 ? "\n" : "", targets[i]);
        }
        rc |= ls_one(s, f, targets[i]);
    }
    return rc;
}

static int cmd_cat(espix_session_t *s, int argc, char **argv)
{
    /* No operand: standard input, until its end. */
    if (argc < 2) {
        bool  owned;
        FILE *in = espix_cmd_stdin(s, &owned);
        if (in == NULL) {
            espix_eprintf(s, "cat: no input\n");
            return 1;
        }
        char   chunk[COPY_CHUNK + 1];
        size_t n;
        while (!espix_shell_stopping(s) &&
               (n = fread(chunk, 1, COPY_CHUNK, in)) > 0) {
            chunk[n] = '\0';
            espix_puts(s, chunk);
            /* A terminal's Ctrl-D ends a short read: picolibc's EOF is not sticky. */
            if (n < COPY_CHUNK && feof(in)) {
                break;
            }
        }
        espix_cmd_stdin_done(in, owned);
        return 0;
    }

    int status = 0;

    for (int i = 1; i < argc; i++) {
        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs))) {
            status = 1;
            continue;
        }

        FILE *f = fopen(abs, "rb");
        if (f == NULL) {
            espix_eprintf(s, "cat: %s: %s\n", abs, strerror(errno));
            status = 1;
            continue;
        }

        char   chunk[COPY_CHUNK + 1];
        size_t n;
        while (!espix_shell_stopping(s) &&
               (n = fread(chunk, 1, COPY_CHUNK, f)) > 0) {
            chunk[n] = '\0';
            espix_puts(s, chunk);
        }
        fclose(f);
    }

    return status;
}

/* The flags mkdir and rmdir share: -p, and -- to end them. Index of the first operand, or -1 after an error. */
static int dir_opts(espix_session_t *s, const char *cmd, int argc, char **argv, bool *parents)
{
    *parents = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p != '\0'; p++) {
            if (*p != 'p') {
                espix_eprintf(s, "%s: unknown option -%c\n", cmd, *p);
                espix_eprintf(s, "usage: %s [-p] [--] <dir>...\n", cmd);
                return -1;
            }
            *parents = true;
        }
    }
    if (i >= argc) {
        espix_eprintf(s, "usage: %s [-p] [--] <dir>...\n", cmd);
        return -1;
    }
    return i;
}

/* Each missing directory on the way to abs, then abs; one that is there already is fine, as -p has it. */
static int mkdir_parents(char *abs)
{
    for (char *p = abs + 1; ; p++) {
        if (*p != '/' && *p != '\0') {
            continue;
        }
        const char c = *p;
        *p = '\0';
        struct stat st;
        int r = 0;
        if (stat(abs, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                errno = (c == '\0') ? EEXIST : ENOTDIR;
                r = -1;
            }
        } else if (mkdir(abs, 0755) != 0 && !(errno == EEXIST && stat(abs, &st) == 0 && S_ISDIR(st.st_mode))) {
            r = -1;
        }
        *p = c;
        if (r != 0 || c == '\0') {
            return r;
        }
    }
}

/* mkdir [-p] [--] <dir>...: -p makes the parents too, and does not mind a directory that exists. */
static int cmd_mkdir(espix_session_t *s, int argc, char **argv)
{
    bool parents;
    const int first = dir_opts(s, "mkdir", argc, argv, &parents);
    if (first < 0) {
        return 1;
    }

    int status = 0;

    for (int i = first; i < argc; i++) {
        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs))) {
            status = 1;
            continue;
        }
        if ((parents ? mkdir_parents(abs) : mkdir(abs, 0755)) != 0) {
            espix_eprintf(s, "mkdir: %s: %s\n", abs, strerror(errno));
            status = 1;
        }
    }

    return status;
}

/* One empty directory, refusing / and /media; false, having said why, when it is not removed. */
static bool rmdir_one(espix_session_t *s, const char *path)
{
    char abs[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, path, abs, sizeof(abs))) {
        return false;
    }
    if (strcmp(abs, "/") == 0 || strcmp(abs, "/media") == 0) {
        espix_eprintf(s, "rmdir: refusing to remove %s\n", abs);
        return false;
    }
    if (rmdir(abs) != 0) {
        espix_eprintf(s, "rmdir: %s: %s\n", abs, strerror(errno));
        return false;
    }
    return true;
}

/* path less its last component, as written; false when there is none left to take. */
static bool strip_last(char *path)
{
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') {
        path[--n] = '\0';
    }
    char *slash = strrchr(path, '/');
    while (slash != NULL && slash > path && slash[-1] == '/') {
        slash--;
    }
    if (slash == NULL || slash == path) {
        return false;
    }
    *slash = '\0';
    return true;
}

/* rmdir [-p] [--] <dir>...: empty directories only, as rmdir(2) -- `rm -r` takes a tree. -p then takes each
 * parent the operand names, as written, until one cannot go, as GNU rmdir does. */
static int cmd_rmdir(espix_session_t *s, int argc, char **argv)
{
    bool parents;
    const int first = dir_opts(s, "rmdir", argc, argv, &parents);
    if (first < 0) {
        return 1;
    }

    int status = 0;

    for (int i = first; i < argc; i++) {
        char path[ESPIX_PATH_MAX];
        strlcpy(path, argv[i], sizeof(path));
        bool ok = rmdir_one(s, path);
        while (ok && parents && strip_last(path)) {
            ok = rmdir_one(s, path);
        }
        if (!ok) {
            status = 1;
        }
    }

    return status;
}

/*
 * rm [-rRf] [--] <path>...
 *
 * The flags follow POSIX: -r and -R recurse (they are the same flag), -f
 * ignores a path that is not there and never reports one, -- ends the options,
 * and the flags combine in any order (-rf, -fr, -Rf). Before this only a
 * leading -r or -rf was read and anything else was taken for a path, so
 * rm -f missing tried to remove a file called -f.
 *
 * -f suppresses only ENOENT. A directory without -r is still an error, and / is
 * still refused, because those are mistakes rather than a missing file.
 */
static int cmd_rm(espix_session_t *s, int argc, char **argv)
{
    bool recursive   = false;
    bool force       = false;
    bool no_more     = false;
    bool saw_operand = false;
    int  status      = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (!no_more && a[0] == '-' && a[1] != '\0') {
            if (strcmp(a, "--") == 0) {
                no_more = true;
                continue;
            }
            for (const char *p = a + 1; *p != '\0'; p++) {
                switch (*p) {
                case 'r':
                case 'R': recursive = true; break;
                case 'f': force     = true; break;
                default:
                    espix_eprintf(s, "rm: unknown option -%c\n", *p);
                    espix_eprintf(s, "usage: rm [-rRf] [--] <path>...\n");
                    return 1;
                }
            }
            continue;
        }

        saw_operand = true;

        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, a, abs, sizeof(abs))) {
            status = 1;
            continue;
        }
        if (strcmp(abs, "/") == 0) {
            espix_eprintf(s, "rm: refusing to remove /\n");
            status = 1;
            continue;
        }

        if (recursive) {
            /*
             * errno first. espix_fs_rm_rf() reports that it failed; errno is
             * what says *why*, and why is the whole answer here -- a read-only
             * volume answers EROFS on the unlink, and "Read-only file system"
             * is useful where esp_err_to_name()'s "ESP_FAIL" is not. Cleared
             * first so a stale value cannot be read as this call's reason.
             */
            errno = 0;
            const esp_err_t err = espix_fs_rm_rf(abs);
            if (err != ESP_OK) {
                if (force && (errno == ENOENT || err == ESP_ERR_NOT_FOUND)) {
                    continue;
                }
                espix_eprintf(s, "rm: %s: %s\n", abs,
                              (errno != 0) ? strerror(errno)
                                           : esp_err_to_name(err));
                status = 1;
            }
        } else if (unlink(abs) != 0) {
            if (force && errno == ENOENT) {
                continue;
            }
            espix_eprintf(s, "rm: %s: %s\n", abs, strerror(errno));
            status = 1;
        }
    }

    /* No operands is a usage error, except under -f, where POSIX says nothing
     * to do is success. */
    if (!saw_operand && !force) {
        espix_eprintf(s, "usage: rm [-rRf] [--] <path>...\n");
        return 1;
    }
    return status;
}

/*
 * Read both files back and compare them, chunk for chunk.
 *
 * Not paranoia. A write into a mounted FAT volume has been measured arriving as
 * an empty file -- once in seven copies -- with every layer reporting success,
 * this command's fflush() and fclose() included: the transfer is lost somewhere
 * under FatFs without an error coming back up (KNOWN-ISSUES.md has the numbers).
 * Reading the copy back is therefore the only way to know it arrived.
 *
 * Buffers from the heap rather than the stack, because this runs on the SSH
 * connection task and that stack is the one that overflowed once already. An
 * allocation failure means "not verified", which is not the same as "wrong", so
 * it is said out loud and does not fail the copy.
 */
static bool copy_arrived(espix_session_t *s, const char *src, const char *dst)
{
    FILE *a = fopen(src, "rb");
    if (a == NULL) {
        return false;
    }
    FILE *b = fopen(dst, "rb");
    if (b == NULL) {
        fclose(a);
        return false;
    }

    char *ca = malloc(CP_CHUNK);
    char *cb = malloc(CP_CHUNK);
    if (ca == NULL || cb == NULL) {
        free(ca);
        free(cb);
        fclose(a);
        fclose(b);
        espix_eprintf(s, "cp: %s: cannot verify (out of memory)\n", dst);
        return true;
    }

    bool same = true;
    while (same) {
        const size_t na = fread(ca, 1, CP_CHUNK, a);
        const size_t nb = fread(cb, 1, CP_CHUNK, b);

        if (na != nb || (na > 0 && memcmp(ca, cb, na) != 0)) {
            same = false;
        } else if (na < CP_CHUNK) {
            break;                      /* both ended, at the same place */
        }
    }

    free(ca);
    free(cb);
    fclose(a);
    fclose(b);
    return same;
}

static int cmd_cp(espix_session_t *s, int argc, char **argv)
{
    if (argc != 3) {
        espix_eprintf(s, "usage: cp <src> <dst>\n");
        return 1;
    }

    char src[ESPIX_PATH_MAX];
    char dst[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[1], src, sizeof(src)) ||
        !espix_cmd_path(s, argv[2], dst, sizeof(dst))) {
        return 1;
    }

    /*
     * Raw open/read/write, not stdio. A bulk copy is one direction, huge
     * sequential blocks and no formatting -- the one case a FILE buys nothing
     * for, and every byte would cross an extra buffer. The SFTP server, which
     * writes the bytes a copy is usually racing, does exactly this and measures
     * about twice as fast. The chunk is the syscall size, so it is large.
     */
    const int in = open(src, O_RDONLY);
    if (in < 0) {
        espix_eprintf(s, "cp: %s: %s\n", src, strerror(errno));
        return 1;
    }

    /* A new file takes the source's permissions, as cp(1) gives them: a copied program stays executable. */
    struct stat sst;
    const mode_t mode = (stat(src, &sst) == 0) ? (sst.st_mode & 0777) : 0644;
    const int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
        espix_eprintf(s, "cp: %s: %s\n", dst, strerror(errno));
        close(in);
        return 1;
    }

    char *chunk = malloc(CP_CHUNK);
    int   status = 0;

    while (chunk != NULL) {
        const ssize_t n = read(in, chunk, CP_CHUNK);
        if (n < 0) {
            espix_eprintf(s, "cp: %s: read failed: %s\n", src, strerror(errno));
            status = 1;
            break;
        }
        if (n == 0) {
            break;
        }
        /* write() may take less than it was given; the rest goes next time. */
        size_t off = 0;
        while (off < (size_t)n) {
            const ssize_t w = write(out, chunk + off, (size_t)n - off);
            if (w < 0) {
                espix_eprintf(s, "cp: %s: write failed: %s\n", dst, strerror(errno));
                status = 1;
                break;
            }
            off += (size_t)w;
        }
        if (status != 0) {
            break;
        }
    }

    if (chunk == NULL) {
        espix_eprintf(s, "cp: no memory\n");
        status = 1;
    }
    free(chunk);
    close(in);

    /*
     * Closed whatever happened; the failure is reported only when there is not
     * one already. That close is not tidiness: it is the only thing that gives
     * the destination's fd back, and short-circuiting it meant one failed copy
     * left the volume answering "busy -- a file is open on it" for good -- which
     * is exactly what a pull mid-copy produces, and how this was found.
     */
    if (close(out) != 0 && status == 0) {
        espix_eprintf(s, "cp: %s: close failed: %s\n", dst, strerror(errno));
        status = 1;
    }

    /*
     * Then look at what arrived. Every layer above has now reported success, and
     * a copy has been measured arriving as an empty file anyway -- so this is the
     * check that would have caught it, rather than the operator noticing later.
     */
    if (status == 0 && !copy_arrived(s, src, dst)) {
        espix_eprintf(s, "cp: %s: the copy did not arrive intact\n", dst);
        status = 1;
    }

    return status;
}

static int cmd_mv(espix_session_t *s, int argc, char **argv)
{
    if (argc != 3) {
        espix_eprintf(s, "usage: mv <src> <dst>\n");
        return 1;
    }

    char src[ESPIX_PATH_MAX];
    char dst[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[1], src, sizeof(src)) ||
        !espix_cmd_path(s, argv[2], dst, sizeof(dst))) {
        return 1;
    }

    if (rename(src, dst) != 0) {
        espix_eprintf(s, "mv: %s -> %s: %s\n", src, dst, strerror(errno));
        return 1;
    }

    return 0;
}

/* ln -s [-f] <target> <link>: into <link> when that is a directory, as ln(1) does. */
static int cmd_ln(espix_session_t *s, int argc, char **argv)
{
    bool symbolic = false, force = false;
    int  i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        for (const char *p = argv[i] + 1; *p != '\0'; p++) {
            symbolic = symbolic || *p == 's';
            force    = force || *p == 'f';
            if (*p != 's' && *p != 'f') {
                espix_eprintf(s, "ln: unknown option -%c\n", *p);
                return 1;
            }
        }
    }
    if (argc - i != 2) {
        espix_eprintf(s, "usage: ln -s [-f] <target> <link>\n");
        return 1;
    }
    if (!symbolic) {
        espix_eprintf(s, "ln: only symbolic links: ln -s\n");
        return 1;
    }

    const char *const target = argv[i];
    char abs[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[i + 1], abs, sizeof(abs))) {
        return 1;
    }
    struct stat st;
    if (stat(abs, &st) == 0 && S_ISDIR(st.st_mode)) {
        const char *const base = strrchr(target, '/');
        if (strlcat(abs, "/", sizeof(abs)) >= sizeof(abs) ||
            strlcat(abs, (base != NULL) ? base + 1 : target, sizeof(abs)) >= sizeof(abs)) {
            espix_eprintf(s, "ln: %s: %s\n", target, strerror(ENAMETOOLONG));
            return 1;
        }
    }
    if (force) {
        (void)unlink(abs);
    }
    if (espix_fs_symlink(target, abs) != 0) {
        espix_eprintf(s, "ln: %s: %s\n", abs, strerror(errno));
        return 1;
    }
    return 0;
}

/* readlink [-f] <path>...: a link's target, or with -f the path without links that it leads to. */
static int cmd_readlink(espix_session_t *s, int argc, char **argv)
{
    const bool real = argc > 1 && strcmp(argv[1], "-f") == 0;
    if (argc < 2 + real) {
        espix_eprintf(s, "usage: readlink [-f] <path>...\n");
        return 1;
    }
    int status = 0;
    for (int i = 1 + real; i < argc; i++) {
        char abs[ESPIX_PATH_MAX], to[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs)) ||
            (real ? espix_fs_real(abs, to, sizeof(to)) : (int)espix_fs_readlink(abs, to, sizeof(to))) < 0) {
            status = 1;
            continue;
        }
        espix_printf(s, "%s\n", to);
    }
    return status;
}

static int cmd_touch(espix_session_t *s, int argc, char **argv)
{
    if (argc < 2) {
        espix_eprintf(s, "usage: touch <file>...\n");
        return 1;
    }

    int status = 0;

    for (int i = 1; i < argc; i++) {
        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs))) {
            status = 1;
            continue;
        }

        FILE *f = fopen(abs, "ab");
        if (f == NULL) {
            espix_eprintf(s, "touch: %s: %s\n", abs, strerror(errno));
            status = 1;
            continue;
        }
        if (fclose(f) != 0) {
            espix_eprintf(s, "touch: %s: %s\n", abs, strerror(errno));
            status = 1;
        }
    }

    return status;
}

/*
 * Parse one chmod spec against the current mode.
 *
 * Octal ("644") or symbolic ("+x", "u-w", "go=rx", and comma-separated clauses
 * of those). On failure *err names the problem, because "chmod: invalid mode"
 * for four different mistakes is how you end up debugging your own shell.
 */
/* The words strerror() would use, for the espix_fs codes these commands see. */
static const char *fs_err(esp_err_t rc)
{
    switch (rc) {
    case ESP_ERR_NOT_FOUND:   return "no such file";
    case ESP_ERR_NOT_ALLOWED: return "operation not permitted";
    case ESP_ERR_INVALID_ARG: return "invalid argument";
    default:                  return esp_err_to_name(rc);
    }
}

static bool chmod_parse(const char *spec, mode_t cur, mode_t *out,
                        const char **err)
{
    if (spec[0] == '\0') {
        *err = "empty mode";
        return false;
    }

    /*
     * Anything starting with a digit is meant as octal, so it is diagnosed as
     * octal even when it is not valid -- "chmod 999" reporting a symbolic
     * syntax error would send you looking in the wrong place.
     */
    if (spec[0] >= '0' && spec[0] <= '9') {
        char      *end = NULL;
        const long v   = strtol(spec, &end, 8);

        if (*end != '\0' || v < 0) {
            *err = "not an octal mode (digits 0-7 only)";
            return false;
        }
        if (v > ESPIX_MODE_BITS) {
            *err = "mode out of range (at most four octal digits)";
            return false;
        }
        *out = (mode_t)v;
        return true;
    }

    mode_t mode = cur;
    const char *p = spec;

    for (;;) {
        mode_t who = 0;

        for (; *p != '\0' && strchr("ugoa", *p) != NULL; p++) {
            switch (*p) {
            case 'u': who |= 0700; break;
            case 'g': who |= 0070; break;
            case 'o': who |= 0007; break;
            default:  who |= 0777; break;
            }
        }
        if (who == 0) {
            who = 0777;          /* a bare "+x" means all three classes */
        }

        const char op = *p;
        if (op != '+' && op != '-' && op != '=') {
            *err = "expected +, - or = after u/g/o/a";
            return false;
        }
        p++;

        mode_t bits = 0;
        mode_t high = 0;        /* setuid/setgid/sticky: outside the triads */

        for (; *p != '\0' && *p != ','; p++) {
            switch (*p) {
            case 'r': bits |= 0444; break;
            case 'w': bits |= 0222; break;
            case 'x': bits |= 0111; break;
            case 's':
                /* Which of the two `s` means is decided by the class named:
                 * `u+s` is setuid, `g+s` is setgid, `a+s` is both. */
                if (who & 0700) high |= S_ISUID;
                if (who & 0070) high |= S_ISGID;
                break;
            case 't':
                /* Written `+t` far more often than `o+t`, and it belongs to the
                 * directory rather than to a class, so the class is ignored. */
                high |= S_ISVTX;
                break;
            default:
                *err = "expected r, w, x, s or t";
                return false;
            }
        }

        bits &= who;

        /* `=` replaces the named classes outright, high bits included, or
         * `u=rw` would leave a setuid behind that nobody asked to keep. */
        mode_t who_high = 0;
        if (who & 0700) who_high |= S_ISUID;
        if (who & 0070) who_high |= S_ISGID;
        if (who & 0007) who_high |= S_ISVTX;

        if (op == '+') {
            mode |= bits | high;
        } else if (op == '-') {
            mode &= ~(bits | high);
        } else {
            mode = (mode & ~(who | who_high)) | bits | high;
        }

        if (*p != ',') {
            break;
        }
        p++;
    }

    *out = mode & ESPIX_MODE_BITS;
    return true;
}

static int cmd_chmod(espix_session_t *s, int argc, char **argv)
{
    if (argc < 3) {
        espix_eprintf(s, "usage: chmod <mode> <path>...\n");
        return 1;
    }

    int status = 0;

    for (int i = 2; i < argc; i++) {
        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs))) {
            status = 1;
            continue;
        }

        struct stat st;
        if (stat(abs, &st) != 0) {
            espix_eprintf(s, "chmod: %s: %s\n", abs, strerror(errno));
            status = 1;
            continue;
        }

        mode_t      mode = 0;
        const char *err  = NULL;

        if (!chmod_parse(argv[1], st.st_mode & ESPIX_MODE_BITS, &mode, &err)) {
            espix_eprintf(s, "chmod: %s: %s\n", argv[1], err);
            return 1;           /* the mode is wrong for every path, not one */
        }

        /*
         * espix acts on all twelve bits, but not on every bit for every kind of
         * file. The combinations it would have to store and ignore are refused
         * by name here rather than silently masked, which is the same call the
         * octal range makes -- being told beats reading the mode back later and
         * finding it did nothing.
         *
         * This is checked per path, not once, because the same `chmod +t` is
         * right for a directory and meaningless for a file beside it.
         */
        const bool is_dir = S_ISDIR(st.st_mode);

        if (is_dir && (mode & (S_ISUID | S_ISGID))) {
            espix_eprintf(s, "chmod: %s: setuid and setgid on a directory mean "
                            "group inheritance, which espix does not "
                            "implement\n", abs);
            status = 1;
            continue;
        }
        if (!is_dir && (mode & S_ISVTX)) {
            espix_eprintf(s, "chmod: %s: the sticky bit only applies to a "
                            "directory\n", abs);
            status = 1;
            continue;
        }

        /*
         * errno first, as rm does: espix_fs_chmod() reports that it failed, and
         * errno is what says why. A read-only ext volume answers EROFS there, and
         * "Read-only file system" is the answer where fs_err()'s "operation not
         * permitted" reads as a permission problem. Cleared first so a stale value
         * cannot be read as this call's reason.
         */
        errno = 0;
        const esp_err_t rc = espix_fs_chmod(abs, mode);
        if (rc != ESP_OK) {
            espix_eprintf(s, "chmod: %s: %s\n", abs,
                          (errno != 0) ? strerror(errno) : fs_err(rc));
            status = 1;
        }
    }

    return status;
}

#define DF_USAGE "usage: df [-h]\n"

/*
 * Flags parsed rather than ignored, which is the whole of the change here.
 *
 * This used to be `(void)argc; (void)argv;`, so `df -h` printed 1K blocks and
 * exited 0 -- and so did `df -Z`. Silently accepting a flag you do not
 * implement is worse than rejecting it: the caller reads the answer believing
 * it is the answer to what they asked. ls_parse() above already had the right
 * shape for this; the only difference is that df takes no operand.
 */
static int cmd_df(espix_session_t *s, int argc, char **argv)
{
    bool human = false;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || argv[i][1] == '\0') {
            /* There is one filesystem and df already names it. An operand is a
             * misunderstanding worth correcting rather than ignoring. */
            espix_eprintf(s, "df: %s: df reports every mounted filesystem and "
                             "takes no operand\n" DF_USAGE, argv[i]);
            return 1;
        }
        for (const char *c = argv[i] + 1; *c != '\0'; c++) {
            switch (*c) {
            case 'h': human = true; break;
            default:
                espix_eprintf(s, "df: unknown option '-%c'\n" DF_USAGE, *c);
                return 1;
            }
        }
    }

    espix_fs_info_t info;
    const esp_err_t st = espix_fs_stat_root(&info);
    if (st == ESP_ERR_INVALID_STATE) {
        espix_eprintf(s, "df: rootfs not mounted\n");
        return 1;
    }
    if (st != ESP_OK) {
        espix_eprintf(s, "df: /: %s\n", strerror(errno));
        return 1;
    }

    const unsigned total_k = (unsigned)(info.total_bytes / 1024);
    const unsigned used_k  = (unsigned)(info.used_bytes / 1024);
    const unsigned pct     = (info.total_bytes > 0)
                             ? (unsigned)((info.used_bytes * 100) / info.total_bytes)
                             : 0;

    /* ls_size() rather than a second formatter: -h means the same thing in both
     * commands, and two implementations of "1.5M" drift. Twenty-four rather than
     * sixteen bytes because the plain column is a 64-bit count: a 3.1TB volume is
     * 3,371,628,178 1K-blocks, ten digits before the terminator. */
    char c_total[24];
    char c_used[24];
    char c_avail[24];

    if (human) {
        /* uint64_t all the way to the formatter: espix_cmd_size() takes one, and
         * an off_t on the way there is 32 bits on this target -- which is how a
         * 6GB volume once printed as 2.0G. The volume rows below never had the
         * cast; this row did. */
        ls_size(c_total, sizeof(c_total), info.total_bytes, true);
        ls_size(c_used,  sizeof(c_used),  info.used_bytes,  true);
        ls_size(c_avail, sizeof(c_avail),
                info.total_bytes - info.used_bytes, true);
    } else {
        snprintf(c_total, sizeof(c_total), "%u", total_k);
        snprintf(c_used,  sizeof(c_used),  "%u", used_k);
        snprintf(c_avail, sizeof(c_avail), "%u", total_k - used_k);
    }

    /* "Size" under -h, as GNU df does: the numbers are no longer 1K blocks and
     * a header that says they are would be the same lie in a smaller place. */
    espix_printf(s, "%-16s %11s %11s %11s %5s %s\n",
                 "Filesystem", human ? "Size" : "1K-blocks", "Used",
                 "Available", "Use%", "Mounted on");
    /*
     * Still "littlefs" on "/", and both halves are still true even though `/`
     * is served by espix's own VFS now: that layer holds no storage, it holds
     * the name and the policy. The filesystem underneath really is LittleFS.
     * (Linux shows `overlay` for a stacking filesystem, but overlayfs has an
     * upper layer with storage of its own; espix's does not.)
     *
     * espix_fs_stat_root() resolves by partition label rather than by path, so
     * it never noticed the change.
     */
    espix_printf(s, "%-16s %11s %11s %11s %4u%% %s\n",
                 "littlefs", c_total, c_used, c_avail, pct, "/");

    /*
     * Then a row per mounted volume, in the same shape.
     *
     * df was rootfs-only because nothing could ask a mounted volume how full it
     * was. Both drivers answer now: espix_fs_stat_fat() for FAT and exFAT,
     * espix_fs_stat_ext() for ext. A mount that cannot answer -- one whose device
     * has been pulled, or a type with no driver -- is left out rather than
     * printed as zero, because a row claiming no space at all is worse than no
     * row. The first column is the *source*, as GNU df has it, and its type is
     * kept beside it in the mount record (espix_blk_mount_type()); that is also
     * what says which of the two to ask.
     */
    for (size_t i = 0; ; i++) {
        char path[ESPIX_PATH_MAX];

        if (espix_fs_mount_at(i, path, sizeof(path)) != ESP_OK) {
            break;
        }

        /* The record's type, not the path: by now the path is a mounted volume
         * and only the record says what is under it. */
        char type[16];
        if (!espix_blk_mount_type(path, type, sizeof(type))) {
            continue;
        }

        uint64_t  total  = 0;
        uint64_t  free_b = 0;
        esp_err_t serr;

#if CONFIG_ESPIX_FS_EXT4
        if (espix_usb_fstype_is_ext(type)) {
            serr = espix_fs_stat_ext(path, &total, &free_b);
        } else
#endif
        {
            serr = espix_fs_stat_fat(path, &total, &free_b);
        }
        if (serr != ESP_OK) {
            continue;
        }

        const uint64_t used_b = (total > free_b) ? (total - free_b) : 0;
        const unsigned pct_v  = (total > 0)
                              ? (unsigned)((used_b * 100) / total) : 0;

        if (human) {
            ls_size(c_total, sizeof(c_total), total,  true);
            ls_size(c_used,  sizeof(c_used),  used_b, true);
            ls_size(c_avail, sizeof(c_avail), free_b, true);
        } else {
            /* 64-bit, and the available figure is derived in 64-bit rather than
             * from two truncated ones: 1K-blocks of a 3.1TB volume is over 2^32,
             * so the old 32-bit columns both wrapped and could subtract into a
             * negative that printed as a huge number. */
            snprintf(c_total, sizeof(c_total), "%llu",
                     (unsigned long long)(total / 1024));
            snprintf(c_used,  sizeof(c_used),  "%llu",
                     (unsigned long long)(used_b / 1024));
            snprintf(c_avail, sizeof(c_avail), "%llu",
                     (unsigned long long)(free_b / 1024));
        }

        /*
         * The source, not the type: GNU df's first column, and the name that can
         * be typed back into `mount` or `umount`. A mount with no record here is
         * one df should not have found, so it says so rather than printing a
         * volume as if it came from nowhere.
         */
        char source[ESPIX_PATH_MAX];
        if (!espix_blk_mount_source(path, source, sizeof(source))) {
            snprintf(source, sizeof(source), "-");
        }

        espix_printf(s, "%-16s %11s %11s %11s %4u%% %s\n",
                     source, c_total, c_used, c_avail, pct_v, path);
    }

    return 0;
}

/*
 * Resolve "esp", "1000" or "" into a uid.
 *
 * A bare number is taken as an id even when no account claims it, which is what
 * lets ownership be handed to a user that does not exist yet -- the same
 * latitude chown(1) gives, and the reason an unknown *name* is still an error:
 * a typo should not silently become "leave it alone".
 */
static bool id_of(espix_session_t *s, const char *who, const char *cmd,
                  bool is_group, uint16_t *out)
{
    if (who[0] == '\0') {
        *out = ESPIX_FS_KEEP_ID;
        return true;
    }

    char *end = NULL;
    const unsigned long n = strtoul(who, &end, 10);
    if (*end == '\0' && end != who) {
        if (n > UINT16_MAX) {
            espix_eprintf(s, "%s: %s: id out of range\n", cmd, who);
            return false;
        }
        *out = (uint16_t)n;
        return true;
    }

    /* The two are different namespaces. Resolving a group through the account
     * table was only ever right while every gid equalled its uid. */
    if (is_group) {
        if (!espix_auth_group_id(who, out)) {
            espix_eprintf(s, "%s: %s: no such group\n", cmd, who);
            return false;
        }
        return true;
    }

    espix_user_t account;
    if (espix_auth_lookup(who, &account) != ESP_OK) {
        espix_eprintf(s, "%s: %s: no such user\n", cmd, who);
        return false;
    }
    *out = account.uid;
    return true;
}

/*
 * chown [user][:group] <path>..., and chgrp through the same function.
 *
 * Nothing here checks for root. It does not have to: espix_fs_chown() writes
 * through the same filesystem as everything else, so the permission check on
 * the path is what refuses an unprivileged caller. One place to be right.
 */
static int cmd_chown(espix_session_t *s, int argc, char **argv)
{
    const bool is_chgrp = (strcmp(argv[0], "chgrp") == 0);

    if (argc < 3) {
        espix_eprintf(s, "usage: %s\n",
                     is_chgrp ? "chgrp <group> <path>..."
                              : "chown <user>[:<group>] <path>...");
        return 1;
    }

    uint16_t uid = ESPIX_FS_KEEP_ID;
    uint16_t gid = ESPIX_FS_KEEP_ID;

    if (is_chgrp) {
        if (!id_of(s, argv[1], argv[0], true, &gid)) {
            return 1;
        }
    } else {
        char spec[ESPIX_USER_MAX * 2 + 2];
        strlcpy(spec, argv[1], sizeof(spec));

        char *colon = strchr(spec, ':');
        if (colon != NULL) {
            *colon = '\0';
            if (!id_of(s, colon + 1, argv[0], true, &gid)) {
                return 1;
            }
        }
        if (!id_of(s, spec, argv[0], false, &uid)) {
            return 1;
        }
        /*
         * `chown user file` moves the group to that user's *primary* group, the
         * way chown(1) does. Taking the uid worked only while every account's
         * gid equalled it; now that groups are real, the account record is the
         * only thing that knows.
         */
        if (colon == NULL && uid != ESPIX_FS_KEEP_ID) {
            espix_user_t account;
            gid = (espix_auth_lookup(spec, &account) == ESP_OK) ? account.gid
                                                                : uid;
        }
    }

    int status = 0;

    for (int i = 2; i < argc; i++) {
        char abs[ESPIX_PATH_MAX];
        if (!espix_cmd_path(s, argv[i], abs, sizeof(abs))) {
            status = 1;
            continue;
        }

        /* errno first, and on stderr: see the note in cmd_chmod(). */
        errno = 0;
        const esp_err_t rc = espix_fs_chown(abs, uid, gid);
        if (rc != ESP_OK) {
            espix_eprintf(s, "%s: %s: %s\n", argv[0], abs,
                          (errno != 0) ? strerror(errno) : fs_err(rc));
            status = 1;
        }
    }

    return status;
}

static espix_cmd_t s_fs_cmds[] = {
    { .name = "pwd",   .fn = cmd_pwd, .shell = true, .bin = true,
      .help = "print the working directory",     .usage = "pwd" },
    { .name = "cd",    .fn = cmd_cd, .shell = true,
      .help = "change the working directory",    .usage = "cd [dir]" },
    { .name = "ls",    .fn = cmd_ls,
      .help = "list directory contents",         .usage = "ls [-1adhiltr] [path]",
      /* A filesystem read or write is the deepest thing a command does: the
       * stack canary caught `cat` on the session task, at 6144. */
      .stack = 8192 },
    { .name = "cat",   .fn = cmd_cat,
      .help = "print files",                     .usage = "cat <file>...",
      .stack = 8192 },
    { .name = "mkdir", .fn = cmd_mkdir,
      .help = "create directories",              .usage = "mkdir [-p] [--] <dir>...",
      .stack = 8192 },
    { .name = "rmdir", .fn = cmd_rmdir,
      .help = "remove empty directories",        .usage = "rmdir [-p] [--] <dir>...",
      .stack = 8192 },
    { .name = "rm",    .fn = cmd_rm,
      .help = "remove files or directories",     .usage = "rm [-rRf] [--] <path>...",
      /* Traversal, and the filesystem underneath: 4096 is the same figure the
       * other commands that reach into a filesystem ask for. */
      .stack = 8192 },
    { .name = "cp",    .fn = cmd_cp,
      .help = "copy a file",                     .usage = "cp <src> <dst>",
      .stack = 8192 },
    { .name = "mv",    .fn = cmd_mv,
      .help = "move or rename a file",           .usage = "mv <src> <dst>",
      .stack = 8192 },
    { .name = "ln",    .fn = cmd_ln,
      .help = "make a symbolic link",           .usage = "ln -s [-f] <target> <link>",
      .stack = 8192 },
    { .name = "readlink", .fn = cmd_readlink,
      .help = "print where a symbolic link leads", .usage = "readlink [-f] <path>...",
      .stack = 8192 },
    { .name = "touch", .fn = cmd_touch,
      .help = "create empty files",              .usage = "touch <file>...",
      .stack = 8192 },
    { .name = "chmod", .fn = cmd_chmod,
      .help = "change file mode bits",           .usage = "chmod <mode> <path>...",
      .stack = 8192 },
    { .name = "chown", .fn = cmd_chown,
      .help = "change file owner",               .usage = "chown <user>[:<group>] <path>...",
      .stack = 8192 },
    { .name = "chgrp", .fn = cmd_chown,
      .help = "change file group",               .usage = "chgrp <group> <path>...",
      .stack = 8192 },
    { .name = "df",    .fn = cmd_df,
      .help = "report filesystem usage",         .usage = "df [-h]",
      /* statvfs reaches into the filesystem: lwext4's, for an ext mount. */
      .stack = 8192 },
};

void espix_cmds_register_fs(void)
{
    espix_cmds_register_table(s_fs_cmds,
                             sizeof(s_fs_cmds) / sizeof(s_fs_cmds[0]));
}
