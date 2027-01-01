/*
 * Putting packages in and taking them out, so that a power cut at any moment leaves the old or the new.
 *
 * A package comes together in PKG_NEW: its control file, its scripts, and `list`, every path it has. Its
 * files wait beside their places as <path>.pkgnew. Then PKG_NEW/ready appears, and from there on it
 * counts: the files take their places and PKG_NEW becomes PKG_INSTALLED/<name>. Whatever starts next
 * undoes what has no `ready` yet, and completes what has. `ready` stays until postinst has run. A removal
 * that has begun is completed, too.
 */
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include "espix_mem.h"
#include "pkg.h"

#define READY     "/ready"              /* holds the version that was there before, or "-" */
#define REMOVING  PKG_DIR "/removing"  /* holds the name of the one that is going */
#define DOWNLOAD  "/pkg-download.deb"
#define UNITS     "/etc/systemd/system"
#define LATER     ". The next pkg command goes on from here"
#define CHUNK     4096
#define LIST_MAX  (256 * 1024)
#define AT_ONCE   64
#define ROOM_KEPT (64 * 1024)

/* What is in a list: a file, a link, a directory made for it, and one that an older version made. */
enum { L_FILE = 'f', L_LINK = 'l', L_DIR = 'd', L_OLD_DIR = 'D' };

/* ------------------------------------------------------------------ */
/* Small things                                                        */
/* ------------------------------------------------------------------ */

void pkg_say(const espix_pkg_ui_t *ui, const char *fmt, ...)
{
    char    line[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ui->say(ui->ctx, line);
}

int pkg_fail(const espix_pkg_ui_t *ui, const char *fmt, ...)
{
    char    line[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ui->warn(ui->ctx, line);
    return 1;
}

char *pkg_read_file(const char *path, size_t max)
{
    struct stat st;
    FILE *const f = fopen(path, "rb");
    char       *t = NULL;

    if (f != NULL && fstat(fileno(f), &st) == 0 && (size_t)st.st_size <= max) {
        t = espix_any_malloc((size_t)st.st_size + 1);
        const size_t n = (t != NULL) ? fread(t, 1, (size_t)st.st_size, f) : 0;
        if (t != NULL) {
            t[n] = '\0';
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return t;
}

static bool write_file(const char *path, const char *text, size_t n)
{
    FILE *const f  = fopen(path, "wb");
    const bool  ok = f != NULL && fwrite(text, 1, n, f) == n;

    return (f != NULL) && (fclose(f) == 0) && ok;
}

/* Whole or not at all. */
static bool put_file(const char *path, const char *text)
{
    char tmp[PKG_PATH_MAX + 8];

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    return write_file(tmp, text, strlen(text)) && rename(tmp, path) == 0;
}

static bool exists(const char *path)
{
    uint32_t mode;
    return pkg_os_lstat(path, &mode, NULL) == 0;
}

/* A file that may be missing. False: it is there, and there is no memory for it. */
static bool read_own(const char *path, size_t max, char **text)
{
    *text = pkg_read_file(path, max);
    return *text != NULL || !exists(path);
}

/* One of our own directories, which has only files. */
static void drop_dir(const char *dir)
{
    char path[PKG_PATH_MAX * 2];
    DIR *const d = opendir(dir);

    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            unlink(path);
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    rmdir(dir);
}

static void in_dir(char out[PKG_PATH_MAX], const char *name, const char *file)
{
    snprintf(out, PKG_PATH_MAX, PKG_INSTALLED "/%s%s", name, file);
}

/* A package's record goes in one step. */
static bool forget(const char *dir)
{
    drop_dir(PKG_DIR "/old");
    const bool ok = rename(dir, PKG_DIR "/old") == 0;
    drop_dir(PKG_DIR "/old");
    return ok;
}

/* ------------------------------------------------------------------ */
/* Lists                                                               */
/* ------------------------------------------------------------------ */

/* "f /bin/x\n" and so on, in the order of the package: a directory before what is in it. */
typedef struct {
    char  *s;
    size_t n, cap;
} text_t;

static bool text_add(text_t *t, char kind, const char *path)
{
    const size_t k = strlen(path) + 3;

    if (t->n + k + 1 > t->cap) {
        const size_t cap = MAX(t->cap * 2, 1024);
        char *const  s   = (cap <= LIST_MAX) ? espix_any_realloc(t->s, cap) : NULL;
        if (s == NULL) {
            return false;
        }
        t->s   = s;
        t->cap = cap;
    }
    t->n += (size_t)snprintf(t->s + t->n, t->cap - t->n, "%c %s\n", kind, path);
    return true;
}

/* The next line, cut out of *p; 0 at the end. */
static char list_next(char **p, char **path)
{
    char *const line = *p;
    const size_t n = strcspn(line, "\n");

    if (n < 3) {
        return 0;
    }
    *p = line + n + (line[n] == '\n');
    line[n] = '\0';
    *path = line + 2;
    return line[0];
}

/* The kind `path` has in a list, 0 when it is not there. `below`: when something under it is. */
static char list_has(const char *list, const char *path, bool below)
{
    const size_t n = strlen(path);

    for (const char *s = list; s != NULL && *s != '\0'; ) {
        const char *const end = s + strcspn(s, "\n");
        if ((size_t)(end - s) >= n + 2 && memcmp(s + 2, path, n) == 0 && (below ? s[2 + n] == '/' : s + 2 + n == end)) {
            return s[0];
        }
        s = (*end == '\n') ? end + 1 : end;
    }
    return 0;
}

static bool installed_list(const char *name, char **list)
{
    char path[PKG_PATH_MAX];

    in_dir(path, name, "/list");
    return read_own(path, LIST_MAX, list);
}

/* Which package but `but` has the path: 1, 0 for none, or -1 without memory. */
static int owner_of(const pkg_list_t *have, const char *path, const char *but, char out[PKG_NAME_MAX])
{
    bool found = false;

    for (int i = 0; i < have->n && !found; i++) {
        const pkg_t *const p    = &have->v[i];
        char              *list = NULL;
        if (strcmp(p->name, but) != 0 && !installed_list(p->name, &list)) {
            return -1;
        }
        const char kind = (list != NULL) ? list_has(list, path, false) : 0;
        found = kind == L_FILE || kind == L_LINK;
        if (found) {
            strlcpy(out, p->name, PKG_NAME_MAX);
        }
        free(list);
    }
    return found;
}

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */

static bool is_conf(const char *path)
{
    return strncmp(path, "/etc/", 5) == 0;
}

/* The hash a settings file had in the package, from its `conf`: "hash path\n". */
static bool conf_hash(const char *conf, const char *path, char out[65])
{
    for (const char *s = conf; s != NULL && *s != '\0'; ) {
        const size_t n = strcspn(s, "\n");
        if (n > 65 && strncmp(s + 65, path, n - 65) == 0 && path[n - 65] == '\0') {
            memcpy(out, s, 64);
            out[64] = '\0';
            return true;
        }
        s += n + (s[n] == '\n');
    }
    return false;
}

/* A settings file that is not as its package brought it. */
static bool changed(const char *path, const char *conf)
{
    char was[65], is[65];

    return !conf_hash(conf, path, was) || !pkg_os_sha256(path, is) || strcmp(was, is) != 0;
}

/* ------------------------------------------------------------------ */
/* What is installed                                                   */
/* ------------------------------------------------------------------ */

static int by_name(const void *a, const void *b)
{
    return strcmp(((const pkg_t *)a)->name, ((const pkg_t *)b)->name);
}

static bool load_installed(const espix_pkg_ui_t *ui, pkg_list_t *l)
{
    DIR *const d = opendir(PKG_INSTALLED);

    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        char        path[PKG_PATH_MAX];
        const char *why = "its control file cannot be read";
        if (!pkg_name_ok(e->d_name)) {
            continue;
        }
        in_dir(path, e->d_name, "/control");
        char *text;
        if (!read_own(path, PKG_TEXT_MAX, &text)) {
            closedir(d);
            pkg_fail(ui, "out of memory");
            return false;
        }
        const int   was  = l->n;
        if (text == NULL || !pkg_parse(l, text, NULL, &why) || l->n != was + 1 || strcmp(l->v[was].name, e->d_name) != 0) {
            l->n = was;
            pkg_fail(ui, "%s: %s", e->d_name, why);
            continue;
        }
        in_dir(path, e->d_name, READY);
        l->v[was].unfinished = exists(path);
    }
    if (d != NULL) {
        closedir(d);
    }
    if (l->n > 1) {
        qsort(l->v, (size_t)l->n, sizeof(l->v[0]), by_name);
    }
    if (!pkg_board(l)) {
        pkg_fail(ui, "out of memory");
        return false;
    }
    return true;
}

/* The board is the last in the list: no directory has it. */
static bool is_board(const pkg_list_t *l, const pkg_t *p)
{
    return p == &l->v[l->n - 1];
}

/* ------------------------------------------------------------------ */
/* Scripts                                                             */
/* ------------------------------------------------------------------ */

/* Debian's: its name, what is being done, and a version. True when there is none, too. */
static bool script(const espix_pkg_ui_t *ui, const char *dir, const char *which, const char *what, const char *version)
{
    char path[PKG_PATH_MAX];

    snprintf(path, sizeof(path), "%s/%s", dir, which);
    if (ui->run == NULL || !exists(path)) {
        return true;
    }
    char *argv[] = { path, (char *)what, (char *)version, NULL };
    const int rc = ui->run(ui->ctx, (version != NULL) ? 3 : 2, argv);
    if (rc != 0) {
        pkg_fail(ui, "the script %s %s ended with %d", which, what, rc);
    }
    return rc == 0;
}

static const char *const s_scripts[] = { "preinst", "postinst", "prerm", "postrm" };

/* One from no signed source is shown, and runs only if that is wanted. */
static bool scripts_wanted(const espix_pkg_ui_t *ui, const char *name)
{
    bool any = false;

    for (int i = 0; i < 4; i++) {
        char path[PKG_PATH_MAX];
        snprintf(path, sizeof(path), PKG_NEW "/%s", s_scripts[i]);
        char *text;
        if (!read_own(path, PKG_TEXT_MAX, &text)) {
            pkg_fail(ui, "out of memory");
            return false;
        }
        if (text != NULL) {
            any = true;
            pkg_say(ui, "---- %s\n", s_scripts[i]);
            ui->say(ui->ctx, text);
            pkg_say(ui, "----\n");
        }
        free(text);
    }
    if (!any) {
        return true;
    }
    char q[PKG_NAME_MAX + 80];
    snprintf(q, sizeof(q), "%s is not signed, and runs this as root. Go on? [y/N] ", name);
    return ui->ask(ui->ctx, q);
}

/* ------------------------------------------------------------------ */
/* In                                                                  */
/* ------------------------------------------------------------------ */

static void undo(void)
{
    char *list, *again = NULL, *path, kind, tmp[PKG_PATH_MAX + sizeof(PKG_TMP_EXT)];

    if (!read_own(PKG_NEW "/list", LIST_MAX, &list) || (list != NULL && (again = strdup(list)) == NULL)) {
        free(list);
        return;                         /* the next pkg command does it */
    }

    for (char *p = list; p != NULL && (kind = list_next(&p, &path)) != 0; ) {
        if (kind == L_FILE || kind == L_LINK) {
            snprintf(tmp, sizeof(tmp), "%s" PKG_TMP_EXT, path);
            unlink(tmp);
        }
    }
    free(list);

    /* What was made for it, the innermost first: one that is not empty stays. */
    for (char *e = (again != NULL) ? again + strlen(again) : NULL; e != NULL && e > again; ) {
        e[-1] = '\0';
        char *const line = memrchr(again, '\n', (size_t)(e - 1 - again));
        char *const s    = (line != NULL) ? line + 1 : again;
        if (s[0] == L_DIR) {
            rmdir(s + 2);
        }
        e = s;
    }
    free(again);
    drop_dir(PKG_NEW);
}

/* One file to its place. A changed settings file keeps it, and the new one goes beside it. */
static bool settle(const espix_pkg_ui_t *ui, const char *path, char kind, const char *old_conf)
{
    char tmp[PKG_PATH_MAX + sizeof(PKG_TMP_EXT)], beside[PKG_PATH_MAX + 8], now[65], new[65];

    snprintf(tmp, sizeof(tmp), "%s" PKG_TMP_EXT, path);
    if (!exists(tmp)) {
        return true;                    /* done before a cut */
    }
    if (kind == L_FILE && is_conf(path)) {
        const bool there = exists(path);
        char was[65];
        if (!there && conf_hash(old_conf, path, was)) {
            unlink(tmp);                /* it was deleted, and stays so */
            return true;
        }
        if (there && changed(path, old_conf) &&
            !(pkg_os_sha256(path, now) && pkg_os_sha256(tmp, new) && strcmp(now, new) == 0)) {
            snprintf(beside, sizeof(beside), "%s.new", path);
            pkg_say(ui, "%s was changed here and stays; the new one is %s\n", path, beside);
            return rename(tmp, beside) == 0;
        }
    }
    return rename(tmp, path) == 0;
}

/* Each service in a list: new, changed, or about to go. At boot none runs yet. */
static void units(const espix_pkg_ui_t *ui, const char *list, pkg_unit_t what)
{
    static const char start[] = "f " UNITS "/";

    for (const char *s = list; ui->run != NULL && s != NULL && *s != '\0'; ) {
        const size_t n = strcspn(s, "\n"), at = sizeof(start) - 1;
        char         name[PKG_NAME_MAX];
        if (n > at && n - at < sizeof(name) && strncmp(s, start, at) == 0) {
            strlcpy(name, s + at, n - at + 1);
            if (strchr(name, '/') == NULL) {
                pkg_os_unit(ui, name, what);
            }
        }
        s += n + (s[n] == '\n');
    }
}

static bool drop_path(const pkg_list_t *have, const char *name, char kind, const char *path, const char *conf)
{
    char other[PKG_NAME_MAX];
    bool kernels = false;
    uint32_t mode;

    if (kind == L_DIR || kind == L_OLD_DIR) {
        rmdir(path);
    } else if (pkg_os_lstat(path, &mode, &kernels) == 0 && !kernels &&
               !(kind == L_FILE && is_conf(path) && changed(path, conf))) {
        const int owned = owner_of(have, path, name, other);
        if (owned < 0) {
            return false;
        }
        if (owned == 0) {
            unlink(path);
        }
    }
    if (kind == L_FILE && is_conf(path)) {
        char beside[PKG_PATH_MAX + 8];
        snprintf(beside, sizeof(beside), "%s.new", path);
        unlink(beside);
    }
    return true;
}

/* Each line of a list from the last to the first, so that a directory comes after what is in it. */
static bool drop_all(const pkg_list_t *have, const char *name, char *list, const char *keep, const char *conf)
{
    for (char *e = (list != NULL) ? list + strlen(list) : NULL; e != NULL && e > list; ) {
        e[-1] = '\0';
        char *const line = memrchr(list, '\n', (size_t)(e - 1 - list));
        char *const s    = (line != NULL) ? line + 1 : list;
        if (list_has(keep, s + 2, false) == 0 && !drop_path(have, name, s[0], s + 2, conf)) {
            return false;
        }
        e = s;
    }
    return true;
}

/* From `ready` on. Can be cut anywhere and begun again. */
static int complete(const espix_pkg_ui_t *ui, const pkg_list_t *have, char name[PKG_NAME_MAX])
{
    char        dir[PKG_PATH_MAX], path_of[PKG_PATH_MAX];
    const char *why  = NULL;
    pkg_list_t  self = { 0 };
    char *const text = pkg_read_file(PKG_NEW "/control", PKG_TEXT_MAX);

    if (text == NULL || !pkg_parse(&self, text, NULL, &why) || self.n != 1) {
        pkg_list_free(&self);
        return pkg_fail(ui, PKG_NEW "/control cannot be read");
    }
    strlcpy(name, self.v[0].name, PKG_NAME_MAX);
    const char *const version = self.v[0].version;

    in_dir(dir, name, "");
    in_dir(path_of, name, "/conf");
    char      *old_conf, *old_list, *const list = pkg_read_file(PKG_NEW "/list", LIST_MAX);
    char *const keep     = (list != NULL) ? strdup(list) : NULL;
    const bool got_conf  = read_own(path_of, LIST_MAX, &old_conf), got_list = installed_list(name, &old_list);
    const bool services  = list_has(keep, UNITS, true) != 0 || list_has(old_list, UNITS, true) != 0;
    int        rc        = (keep != NULL && got_conf && got_list) ? 0 : pkg_fail(ui, "out of memory" LATER);

    char *path, kind;
    for (char *p = list; rc == 0 && (kind = list_next(&p, &path)) != 0; ) {
        if ((kind == L_FILE || kind == L_LINK) && !settle(ui, path, kind, old_conf)) {
            rc = pkg_fail(ui, "%s: %s" LATER, path, strerror(errno));
        }
    }
    if (rc == 0 && !drop_all(have, name, old_list, keep, old_conf)) {
        rc = pkg_fail(ui, "out of memory" LATER);
    }
    if (rc == 0) {
        if (exists(dir)) {
            (void)script(ui, dir, "postrm", "upgrade", version);
            forget(dir);
        }
        mkdir(PKG_INSTALLED, 0755);
        if (rename(PKG_NEW, dir) != 0) {
            rc = pkg_fail(ui, "%s: %s", dir, strerror(errno));
        } else if (services && ui->run != NULL) {
            pkg_os_reread_units();
        }
    }
    free(old_conf);
    free(old_list);
    free(list);
    free(keep);
    pkg_list_free(&self);
    return rc;
}

/* postinst, and then it is installed. */
static int configure(const espix_pkg_ui_t *ui, const char *name)
{
    char dir[PKG_PATH_MAX], ready[PKG_PATH_MAX];

    in_dir(dir, name, "");
    in_dir(ready, name, READY);
    char *was;
    if (!read_own(ready, PKG_NAME_MAX, &was)) {
        return pkg_fail(ui, "out of memory" LATER);
    }
    if (was == NULL) {
        return 0;
    }
    const bool fresh = was[0] == '-', ok = script(ui, dir, "postinst", "configure", fresh ? NULL : was);
    free(was);
    if (!ok) {
        return pkg_fail(ui, "%s is in place, but not set up. The next pkg command tries again", name);
    }
    unlink(ready);
    char *list;
    (void)installed_list(name, &list);
    units(ui, list, fresh ? PKG_UNIT_NEW : PKG_UNIT_CHANGED);
    free(list);
    return 0;
}

/* From `removing` on. */
static int take_out(const espix_pkg_ui_t *ui, const pkg_list_t *have, const char *name)
{
    char dir[PKG_PATH_MAX], path[PKG_PATH_MAX];

    in_dir(dir, name, "");
    if (!exists(dir)) {
        unlink(REMOVING);
        return 0;
    }
    in_dir(path, name, "/conf");
    char      *conf, *list;
    const bool got_conf = read_own(path, LIST_MAX, &conf), got_list = installed_list(name, &list);
    const bool services = ui->run != NULL && list_has(list, UNITS, true) != 0;
    bool       done     = got_conf && got_list;
    if (done) {
        units(ui, list, PKG_UNIT_GOES);
        done = drop_all(have, name, list, NULL, conf);
    }
    free(list);
    free(conf);
    if (!done) {
        return pkg_fail(ui, "out of memory" LATER);
    }
    if (services) {
        pkg_os_reread_units();
    }
    const bool ok = script(ui, dir, "postrm", "remove", NULL);
    const bool gone = forget(dir);
    unlink(REMOVING);
    return (gone && ok) ? 0 : 1;
}

static int finish_removal(const espix_pkg_ui_t *ui, const pkg_list_t *have)
{
    char *name;

    if (!read_own(REMOVING, PKG_NAME_MAX, &name)) {
        return pkg_fail(ui, "out of memory" LATER);
    }
    int rc = 0;
    if (name != NULL && pkg_name_ok(name)) {
        rc = take_out(ui, have, name);
    } else {
        unlink(REMOVING);
    }
    free(name);
    return rc;
}

/* What a cut left behind. */
static int recover(const espix_pkg_ui_t *ui)
{
    pkg_list_t have = { 0 };
    char       name[PKG_NAME_MAX];
    int        rc   = 0;

    drop_dir(PKG_DIR "/old");
    unlink(REMOVING ".tmp");
    unlink(PKG_DIR DOWNLOAD);
    if (!load_installed(ui, &have)) {
        pkg_list_free(&have);
        return 1;
    }
    if (exists(PKG_NEW READY)) {
        rc = complete(ui, &have, name);
        rc = (rc == 0) ? configure(ui, name) : rc;
    } else if (exists(PKG_NEW)) {
        undo();
    }

    rc |= finish_removal(ui, &have);
    for (int i = 0; rc == 0 && i < have.n; i++) {
        if (have.v[i].unfinished) {
            (void)configure(ui, have.v[i].name);
        }
    }
    pkg_list_free(&have);
    return rc;
}

static void to_log(void *ctx, const char *text)
{
    (void)ctx;
    pkg_os_log(text);
}

void pkg_finish_cut(void)
{
    const espix_pkg_ui_t ui = { .say = to_log, .warn = to_log };
    pkg_list_t           have = { 0 };
    char                 name[PKG_NAME_MAX];

    const bool in = exists(PKG_NEW READY), out = exists(REMOVING);
    if ((in || out) && load_installed(&ui, &have)) {
        if (in && complete(&ui, &have, name) == 0) {
            pkg_say(&ui, "the cut installation of %s is complete", name);
        }
        if (out) {
            (void)finish_removal(&ui, &have);
        }
    }
    pkg_list_free(&have);
}

/* The control file and the scripts, into PKG_NEW. */
static const char *unpack_control(const pkg_deb_t *d)
{
    pkg_tar_t   t;
    pkg_entry_t e;
    bool        found = false;
    int         r;

    if (!pkg_tar_open(&t, d, true)) {
        return "out of memory";
    }
    while ((r = pkg_tar_next(&t, &e)) > 0) {
        bool ours = strcmp(e.path, "/control") == 0;
        found = found || ours;
        for (int i = 0; i < 4; i++) {
            ours = ours || strcmp(e.path + 1, s_scripts[i]) == 0;
        }
        if (!ours || e.type != '0') {
            continue;
        }
        char *const text = (e.size <= PKG_TEXT_MAX) ? espix_any_malloc(e.size + 1) : NULL;
        char        path[PKG_PATH_MAX];
        snprintf(path, sizeof(path), PKG_NEW "%.40s", e.path);
        const bool ok = text != NULL && pkg_tar_read(&t, text, e.size) == (ssize_t)e.size &&
                        write_file(path, text, e.size) && pkg_os_attrs(path, (e.path[1] == 'c') ? 0644 : 0755, 0, 0, false);
        free(text);
        if (!ok) {
            t.why = (t.why != NULL) ? t.why : "its control files cannot be written";
            r = -1;
            break;
        }
    }
    pkg_tar_close(&t);
    return (r < 0) ? t.why : found ? NULL : "no control file in it";
}

/* A package has no business there: devices, memory, kernels, homes, and what pkg itself keeps. */
static bool forbidden(const char *path)
{
    static const char *const no[] = { "/dev", "/proc", "/sys", "/run", "/tmp", "/boot", "/home", "/media", "/mnt", PKG_DIR };

    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        const size_t n = strlen(no[i]);
        if (strncmp(path, no[i], n) == 0 && (path[n] == '/' || path[n] == '\0')) {
            return true;
        }
    }
    const size_t n = strlen(path), x = sizeof(PKG_TMP_EXT) - 1;
    return n > x && strcmp(path + n - x, PKG_TMP_EXT) == 0;
}

typedef struct {
    const pkg_list_t *have;
    const char       *name;             /* of the package */
    const char       *old;              /* its list so far, or NULL */
    text_t            list;
    size_t            bytes;
    bool              replace;
    char              err[256];
} check_t;

static bool no(check_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static bool no(check_t *c, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(c->err, sizeof(c->err), fmt, ap);
    va_end(ap);
    return false;
}

/* A directory: there, or on the list to be made. A link is none: it may lead anywhere. */
static bool check_dir(check_t *c, const char *path)
{
    uint32_t mode;

    if (list_has(c->list.s, path, false) != 0) {
        return true;
    }
    if (pkg_os_lstat(path, &mode, NULL) == 0) {
        const char old = list_has(c->old, path, false);
        if (!S_ISDIR(mode)) {
            return no(c, "%s is no directory here", path);
        }
        return (old != L_DIR && old != L_OLD_DIR) || text_add(&c->list, L_OLD_DIR, path) || no(c, "too many files");
    }
    if (forbidden(path)) {
        return no(c, "it wants to make %s, where no package may", path);
    }
    return text_add(&c->list, L_DIR, path) || no(c, "too many files");
}

static bool check_entry(check_t *c, const pkg_entry_t *e)
{
    char     part[PKG_PATH_MAX], other[PKG_NAME_MAX];
    uint32_t mode;
    bool     kernels = false;

    /* Every directory above it. */
    for (const char *s = strchr(e->path + 1, '/'); s != NULL; s = strchr(s + 1, '/')) {
        strlcpy(part, e->path, (size_t)(s - e->path) + 1);
        const char kind = list_has(c->list.s, part, false);
        if (kind == L_FILE || kind == L_LINK) {
            return no(c, "%s is in something that is no directory", e->path);
        }
        if (!check_dir(c, part)) {
            return false;
        }
    }
    if (e->type == '5') {
        const char kind = list_has(c->list.s, e->path, false);
        return (kind == L_FILE || kind == L_LINK) ? no(c, "%s is there twice", e->path) : check_dir(c, e->path);
    }

    if (forbidden(e->path) || strchr(e->path + 1, '/') == NULL) {
        return no(c, "it wants to put %s there, where no package may", e->path);
    }
    if (list_has(c->list.s, e->path, false) != 0 || list_has(c->list.s, e->path, true) != 0) {
        return no(c, "%s is there twice", e->path);
    }
    if (pkg_os_lstat(e->path, &mode, &kernels) == 0 && !kernels) {
        const char mine = list_has(c->old, e->path, false);
        if (S_ISDIR(mode)) {
            return no(c, "%s is a directory here", e->path);
        }
        if (mine != L_FILE && mine != L_LINK) {
            const int owned = owner_of(c->have, e->path, c->name, other);
            if (owned != 0) {
                return (owned < 0) ? no(c, "out of memory") : no(c, "%s belongs to %s", e->path, other);
            }
            if (!c->replace && !is_conf(e->path)) {
                return no(c, "%s is there already, and no package's: --replace takes it over", e->path);
            }
        }
    }
    c->bytes += (e->size + 4095) & ~(size_t)4095;
    return text_add(&c->list, (e->type == '2') ? L_LINK : L_FILE, e->path) || no(c, "too many files");
}

/* Reads all of it once, so that nothing is touched for a package that is damaged or does not fit. */
static bool check_data(const espix_pkg_ui_t *ui, check_t *c, const pkg_deb_t *d)
{
    pkg_tar_t   t;
    pkg_entry_t e;
    int         r;

    if (!pkg_tar_open(&t, d, false)) {
        return no(c, "out of memory");
    }
    while ((r = pkg_tar_next(&t, &e)) > 0) {
        if (ui->stopping(ui->ctx)) {
            r = no(c, "stopped");
            break;
        }
        if (e.path[0] != '\0' && !check_entry(c, &e)) {
            r = 0;
            break;
        }
    }
    if (r < 0) {
        no(c, "it is %s", t.why);
    }
    pkg_tar_close(&t);
    if (c->err[0] != '\0') {
        return false;
    }
    return c->bytes + ROOM_KEPT <= pkg_os_free() ||
           no(c, "no room: it needs %u KB, and %u are free", (unsigned)((c->bytes + ROOM_KEPT) / 1024),
              (unsigned)(pkg_os_free() / 1024));
}

static bool unpack_file(pkg_tar_t *t, const pkg_entry_t *e, const char *tmp, char *buf)
{
    FILE *const f  = fopen(tmp, "wb");
    ssize_t     n  = 0;
    bool        ok = f != NULL;

    while (ok && (n = pkg_tar_read(t, buf, CHUNK)) > 0) {
        ok = fwrite(buf, 1, (size_t)n, f) == (size_t)n;
    }
    ok = ok && n == 0;
    ok = (f == NULL || fclose(f) == 0) && ok;
    return ok && pkg_os_attrs(tmp, e->mode, e->uid, e->gid, false);
}

/* Every file beside its place. The directories are made first, and as the package has them. */
static bool unpack_data(const espix_pkg_ui_t *ui, check_t *c, const pkg_deb_t *d)
{
    pkg_tar_t   t;
    pkg_entry_t e;
    text_t      conf = { 0 };
    char        tmp[PKG_PATH_MAX + sizeof(PKG_TMP_EXT)];
    char *const buf  = espix_any_malloc(CHUNK);
    int         r    = -1;

    if (buf == NULL || !pkg_tar_open(&t, d, false)) {
        free(buf);
        return no(c, "out of memory");
    }
    while (c->err[0] == '\0' && (r = pkg_tar_next(&t, &e)) > 0) {
        if (ui->stopping(ui->ctx)) {
            no(c, "stopped");
            break;
        }
        for (const char *s = strchr(e.path + 1, '/'); e.path[0] != '\0' && s != NULL; s = strchr(s + 1, '/')) {
            strlcpy(tmp, e.path, (size_t)(s - e.path) + 1);
            if (list_has(c->list.s, tmp, false) == L_DIR && mkdir(tmp, 0755) == 0) {
                (void)pkg_os_attrs(tmp, 0755, 0, 0, false);
            }
        }
        if (e.type == '5') {
            if (e.path[0] != '\0' && list_has(c->list.s, e.path, false) == L_DIR) {
                mkdir(e.path, 0755);
                (void)pkg_os_attrs(e.path, e.mode, e.uid, e.gid, false);
            }
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s" PKG_TMP_EXT, e.path);
        unlink(tmp);
        const bool ok = (e.type == '2') ? pkg_os_symlink(e.link, tmp) == 0 && pkg_os_attrs(tmp, 0777, e.uid, e.gid, true)
                                        : unpack_file(&t, &e, tmp, buf);
        if (!ok) {
            no(c, "%s: %s", e.path, (t.why != NULL) ? t.why : strerror(errno));
        } else if (e.type == '0' && is_conf(e.path)) {
            char line[65 + PKG_PATH_MAX];
            if (!pkg_os_sha256(tmp, line)) {
                no(c, "%s cannot be read", tmp);
                break;
            }
            line[64] = ' ';
            strlcpy(line + 65, e.path, PKG_PATH_MAX);
            /* text_add() writes "x line": the kind is cut off when it is saved. */
            if (!text_add(&conf, '#', line)) {
                no(c, "out of memory");
            }
        }
    }
    if (c->err[0] == '\0' && r < 0) {
        no(c, "it is %s", t.why);
    }
    pkg_tar_close(&t);
    free(buf);

    if (c->err[0] == '\0' && conf.n > 0) {
        size_t n = 0;
        for (char *p = conf.s, *line; list_next(&p, &line) != 0; ) {
            const size_t k = strlen(line);
            memmove(conf.s + n, line, k);
            n += k;
            conf.s[n++] = '\n';
        }
        if (!write_file(PKG_NEW "/conf", conf.s, n)) {
            no(c, PKG_NEW "/conf: %s", strerror(errno));
        }
    }
    free(conf.s);
    return c->err[0] == '\0';
}

/* One .deb. `want` is what it has to be. */
static int put_in(const espix_pkg_ui_t *ui, const char *deb, const pkg_t *want, const pkg_list_t *have, bool replace)
{
    pkg_deb_t  d;
    pkg_list_t self = { 0 };
    char       dir[PKG_PATH_MAX];
    check_t    c    = { .have = have, .name = want->name, .replace = replace };
    const pkg_t *const was = pkg_find(have, want->name);
    const char *why = pkg_deb_open(&d, deb);

    if (why != NULL) {
        return pkg_fail(ui, "%s: %s", want->name, why);
    }
    drop_dir(PKG_NEW);
    if (mkdir(PKG_NEW, 0755) != 0) {
        pkg_deb_close(&d);
        return pkg_fail(ui, PKG_NEW ": %s", strerror(errno));
    }

    why = unpack_control(&d);
    char *const text = (why == NULL) ? pkg_read_file(PKG_NEW "/control", PKG_TEXT_MAX) : NULL;
    if (why == NULL && (text == NULL || !pkg_parse(&self, text, NULL, &why) || self.n != 1 ||
                        strcmp(self.v[0].name, want->name) != 0 || strcmp(self.v[0].version, want->version) != 0)) {
        why = (why != NULL) ? why : "it is not the package it should be";
    }
    char *old = NULL;
    if (was != NULL && !installed_list(want->name, &old) && why == NULL) {
        why = "out of memory";
    }
    c.old = old;
    in_dir(dir, want->name, "");

    bool ok = why == NULL && check_data(ui, &c, &d) && (want->src != NULL || scripts_wanted(ui, want->name));
    /* Saved before the first file is made, for undo(). */
    ok = ok && (write_file(PKG_NEW "/list", (c.list.s != NULL) ? c.list.s : "", c.list.n) ||
                no(&c, PKG_NEW "/list: %s", strerror(errno)));
    ok = ok && (was == NULL || script(ui, dir, "prerm", "upgrade", want->version)) &&
         script(ui, PKG_NEW, "preinst", (was != NULL) ? "upgrade" : "install", (was != NULL) ? was->version : NULL);
    ok = ok && unpack_data(ui, &c, &d);
    ok = ok && (put_file(PKG_NEW READY, (was != NULL) ? was->version : "-") || no(&c, PKG_NEW READY ": %s", strerror(errno)));
    pkg_deb_close(&d);
    free(c.list.s);
    free(old);

    int rc = 1;
    if (!ok) {
        if (why != NULL || c.err[0] != '\0') {
            pkg_fail(ui, "%s: %s", want->name, (why != NULL) ? why : c.err);
        }
        undo();
    } else {
        char name[PKG_NAME_MAX], line[PKG_NAME_MAX * 3 + 40];
        rc = complete(ui, have, name);
        if (rc == 0) {
            snprintf(line, sizeof(line), (was != NULL) ? "%s %s, was %s" : "%s %s", want->name, want->version,
                     (was != NULL) ? was->version : "");
            pkg_say(ui, "installed %s\n", line);
            pkg_os_log(line);
            rc = configure(ui, name);
        }
    }
    pkg_list_free(&self);
    return rc;
}

/* ------------------------------------------------------------------ */
/* What is asked for                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    pkg_src_t   *src;
    int          nsrc;
    pkg_list_t   have, index, files;    /* installed; to be had; the .deb files that were named */
    const pkg_t *want[AT_ONCE], *order[AT_ONCE];
    const char  *path[AT_ONCE];         /* of files.v[i] */
    int          n;
    char         err[256], url[sizeof(((pkg_src_t *)0)->url) + PKG_PATH_MAX], deb[PKG_PATH_MAX];
} work_t;

static void work_free(work_t *w)
{
    if (w != NULL) {
        pkg_list_free(&w->have);
        pkg_list_free(&w->index);
        pkg_list_free(&w->files);
        free(w->src);
        free(w);
    }
}

static work_t *work_new(const espix_pkg_ui_t *ui, bool installed, bool index)
{
    work_t *const w = espix_any_calloc(1, sizeof(*w));

    if (w == NULL || (w->src = espix_any_calloc(PKG_SRC_MAX, sizeof(*w->src))) == NULL) {
        work_free(w);
        pkg_fail(ui, "out of memory");
        return NULL;
    }
    w->nsrc = pkg_sources(w->src, PKG_SRC_MAX);
    if ((installed && !load_installed(ui, &w->have)) || (index && !pkg_load_indexes(ui, &w->index, w->src, w->nsrc))) {
        work_free(w);
        return NULL;
    }
    return w;
}

/* For a command that changes something: alone, and with what a cut left behind put right. */
static bool begin(const espix_pkg_ui_t *ui)
{
    if (!pkg_os_lock()) {
        pkg_fail(ui, "another pkg is at work");
        return false;
    }
    mkdir(PKG_DIR, 0755);
    if (access(PKG_DIR, W_OK) != 0) {
        pkg_fail(ui, "only root may do that: sudo pkg ...");
    } else if (recover(ui) == 0) {
        return true;
    }
    pkg_os_unlock();
    return false;
}

static int end(work_t *w, int rc)
{
    work_free(w);
    pkg_os_unlock();
    return rc;
}

static bool is_file(const char *what)
{
    return strchr(what, '/') != NULL || (strlen(what) > 4 && strcmp(what + strlen(what) - 4, ".deb") == 0);
}

/* A file's own control file says which package it is. */
static int add_file(const espix_pkg_ui_t *ui, work_t *w, const char *path)
{
    pkg_deb_t   d;
    const char *why = pkg_deb_open(&d, path);

    if (why == NULL) {
        drop_dir(PKG_NEW);
        why = (mkdir(PKG_NEW, 0755) == 0) ? unpack_control(&d) : strerror(errno);
        char *const text = (why == NULL) ? pkg_read_file(PKG_NEW "/control", PKG_TEXT_MAX) : NULL;
        const int   at   = w->files.n;
        if (why == NULL && (text == NULL || (pkg_parse(&w->files, text, NULL, &why) && w->files.n != at + 1))) {
            why = "its control file cannot be read";
        }
        if (why == NULL) {
            w->path[at] = path;
        }
        pkg_deb_close(&d);
        drop_dir(PKG_NEW);
    }
    return (why != NULL) ? pkg_fail(ui, "%s: %s", path, why) : 0;
}

/* Everything in w->want and what that needs. */
static int install_all(const espix_pkg_ui_t *ui, work_t *w, bool replace)
{
    const int n = pkg_plan(&w->have, &w->index, pkg_arch(), w->want, w->n, w->order, AT_ONCE, w->err, sizeof(w->err));

    if (n < 0) {
        return pkg_fail(ui, "%s", w->err);
    }
    for (int i = 0; i < n; i++) {
        const pkg_t *const p   = w->order[i];
        const char        *deb = NULL;
        bool               asked = false;

        for (int k = 0; k < w->n; k++) {
            asked = asked || w->want[k] == p;
        }
        if (!asked) {
            pkg_say(ui, "%s is needed too\n", p->name);
        }
        if (p->src == NULL) {
            deb = w->path[p - w->files.v];
        } else {
            if (p->file == NULL || p->sha256 == NULL || strlen(p->sha256) != 64 || strstr(p->file, "..") != NULL) {
                return pkg_fail(ui, "%s: its entry in the index is not whole", p->name);
            }
            snprintf(w->url, sizeof(w->url), "%s/%s", p->src->url, p->file);
            snprintf(w->deb, sizeof(w->deb), "%s" DOWNLOAD, pkg_os_cache(p->size));
            if (!pkg_os_fetch(ui, w->url, w->deb, p->sha256, w->err, sizeof(w->err))) {
                return pkg_fail(ui, "%s: %s", p->name, w->err);
            }
            deb = w->deb;
        }
        const int rc = put_in(ui, deb, p, &w->have, replace);
        if (deb == w->deb) {
            unlink(w->deb);
        }
        if (rc != 0) {
            return rc;
        }
        /* The next may need to know whose files these are now. */
        pkg_list_free(&w->have);
        if (!load_installed(ui, &w->have)) {
            return 1;
        }
    }
    return 0;
}

int espix_pkg_install(const espix_pkg_ui_t *ui, int n, char *const *what, bool replace)
{
    bool names = false;

    for (int i = 0; i < n; i++) {
        names = names || !is_file(what[i]);
    }
    if (!begin(ui)) {
        return 1;
    }
    work_t *const w = work_new(ui, true, names);
    if (w == NULL || n > AT_ONCE) {
        return end(w, 1);
    }
    for (int i = 0; i < n; i++) {
        if (is_file(what[i]) && add_file(ui, w, what[i]) != 0) {
            return end(w, 1);
        }
    }
    if (!names) {
        pkg_list_t *const l = &w->index;        /* a file's needs may come from a source */
        pkg_src_t  *const s = w->src;
        for (int i = 0; i < w->nsrc; i++) {
            char path[PKG_PATH_MAX];
            snprintf(path, sizeof(path), PKG_LISTS "/%s.gz", s[i].name);
            if (access(path, F_OK) == 0) {
                (void)pkg_load_indexes(ui, l, s, w->nsrc);
                break;
            }
        }
    }
    for (int i = 0; i < w->files.n; i++) {
        w->want[w->n++] = &w->files.v[i];
    }
    for (int i = 0; i < n; i++) {
        if (is_file(what[i])) {
            continue;
        }
        const pkg_t *const p = pkg_newest(&w->index, what[i], pkg_arch()), *const was = pkg_find(&w->have, what[i]);
        if (p == NULL) {
            return end(w, pkg_fail(ui, "%s: no such package for this board", what[i]));
        }
        if (was != NULL && !replace && pkg_version_cmp(was->version, p->version) >= 0) {
            pkg_say(ui, "%s %s is here already\n", was->name, was->version);
            continue;
        }
        w->want[w->n++] = p;
    }
    return end(w, install_all(ui, w, replace));
}

int espix_pkg_upgrade(const espix_pkg_ui_t *ui, int n, char *const *names)
{
    if (!begin(ui)) {
        return 1;
    }
    work_t *const w = work_new(ui, true, true);
    if (w == NULL) {
        return end(w, 1);
    }
    for (int k = 0; k < n; k++) {
        if (pkg_find(&w->have, names[k]) == NULL) {
            return end(w, pkg_fail(ui, "%s is not installed", names[k]));
        }
    }
    for (int i = 0; i < w->have.n && w->n < AT_ONCE; i++) {
        const pkg_t *const was = &w->have.v[i], *const p = pkg_newest(&w->index, was->name, pkg_arch());
        bool               asked = n == 0;
        for (int k = 0; k < n; k++) {
            asked = asked || strcmp(names[k], was->name) == 0;
        }
        if (asked && p != NULL && !is_board(&w->have, was) && pkg_version_cmp(p->version, was->version) > 0) {
            w->want[w->n++] = p;
        }
    }
    if (w->n == 0) {
        pkg_say(ui, "nothing newer\n");
        return end(w, 0);
    }
    return end(w, install_all(ui, w, false));
}

int espix_pkg_remove(const espix_pkg_ui_t *ui, int n, char *const *names)
{
    if (!begin(ui)) {
        return 1;
    }
    work_t *const w = work_new(ui, true, false);
    if (w == NULL) {
        return end(w, 1);
    }
    for (int i = 0; i < n; i++) {
        const pkg_t *const p = pkg_find(&w->have, names[i]);
        if (p == NULL || is_board(&w->have, p)) {
            return end(w, pkg_fail(ui, "%s is not installed", names[i]));
        }
        if (p->essential) {
            return end(w, pkg_fail(ui, "%s is a part of the system and stays", names[i]));
        }
    }
    if (!pkg_can_go(&w->have, names, n, w->err, sizeof(w->err))) {
        return end(w, pkg_fail(ui, "%s", w->err));
    }

    int rc = 0;
    for (int i = 0; i < n && rc == 0; i++) {
        char dir[PKG_PATH_MAX], line[PKG_NAME_MAX + 16];
        in_dir(dir, names[i], "");
        if (!exists(dir)) {
            continue;                   /* named twice */
        }
        if (!script(ui, dir, "prerm", "remove", NULL) || !put_file(REMOVING, names[i])) {
            rc = pkg_fail(ui, "%s stays", names[i]);
            break;
        }
        rc = take_out(ui, &w->have, names[i]);
        if (exists(dir)) {
            break;
        }
        snprintf(line, sizeof(line), "%s is gone", names[i]);
        pkg_say(ui, "%s\n", line);
        pkg_os_log(line);
    }
    return end(w, rc);
}

/* ------------------------------------------------------------------ */
/* Questions                                                           */
/* ------------------------------------------------------------------ */

int espix_pkg_list(const espix_pkg_ui_t *ui)
{
    work_t *const w = work_new(ui, true, false);

    if (w == NULL) {
        return 1;
    }
    for (int i = 0; i < w->have.n; i++) {
        const pkg_t *const p = &w->have.v[i];
        if (!is_board(&w->have, p)) {
            pkg_say(ui, "%-20s %-16s %s%s\n", p->name, p->version, (p->summary != NULL) ? p->summary : "",
                    p->unfinished ? " (not set up)" : "");
        }
    }
    work_free(w);
    return 0;
}

int espix_pkg_search(const espix_pkg_ui_t *ui, const char *text)
{
    work_t *const w = work_new(ui, false, true);
    int           found = 0;

    if (w == NULL) {
        return 1;
    }
    for (int i = 0; i < w->index.n; i++) {
        const pkg_t *const p = &w->index.v[i];
        if (pkg_newest(&w->index, p->name, pkg_arch()) == p &&
            (text == NULL || strcasestr(p->name, text) != NULL || (p->summary != NULL && strcasestr(p->summary, text) != NULL))) {
            pkg_say(ui, "%-20s %-16s %s\n", p->name, p->version, (p->summary != NULL) ? p->summary : "");
            found++;
        }
    }
    work_free(w);
    return (found > 0) ? 0 : pkg_fail(ui, "nothing found");
}

int espix_pkg_info(const espix_pkg_ui_t *ui, const char *name)
{
    work_t *const w = work_new(ui, true, false);
    char    path[PKG_PATH_MAX];

    if (w == NULL) {
        return 1;
    }
    for (int i = 0; i < w->nsrc; i++) {
        snprintf(path, sizeof(path), PKG_LISTS "/%s.gz", w->src[i].name);
        if (access(path, F_OK) == 0) {
            (void)pkg_load_indexes(ui, &w->index, w->src, w->nsrc);
            break;
        }
    }
    const pkg_t *const has = pkg_find(&w->have, name), *const new = pkg_newest(&w->index, name, pkg_arch());
    const pkg_t *const p   = (new != NULL) ? new : has;
    if (p == NULL) {
        work_free(w);
        return pkg_fail(ui, "%s: no such package for this board", name);
    }

    const struct { const char *what, *is; } row[] = {
        { "Package", p->name }, { "Version", p->version }, { "Installed", (has != NULL) ? has->version : "no" },
        { "Needs", p->depends }, { "Provides", p->provides }, { "Licence", p->license }, { "Homepage", p->homepage },
        { "Source", (p->src != NULL) ? p->src->name : NULL }, { "About", p->summary },
    };
    for (size_t i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
        if (row[i].is != NULL) {
            pkg_say(ui, "%-10s %s\n", row[i].what, row[i].is);
        }
    }
    if (p->size > 0) {
        pkg_say(ui, "%-10s %u KB to fetch, %u KB on the disk\n", "Size", (p->size + 1023) / 1024, p->kb);
    }
    for (const char *m = p->more; m != NULL && *m != '\0'; ) {
        const int n = (int)strcspn(m, "\n");
        pkg_say(ui, "%.*s\n", (n == 2 && m[1] == '.') ? 0 : n, m);      /* " ." is an empty line */
        m += n + (m[n] == '\n');
    }
    work_free(w);
    return 0;
}

int espix_pkg_files(const espix_pkg_ui_t *ui, const char *name)
{
    char *list = NULL;

    if (!pkg_name_ok(name) || !installed_list(name, &list) || list == NULL) {
        return pkg_fail(ui, "%s is not installed", name);
    }
    char *path, kind;
    for (char *p = list; (kind = list_next(&p, &path)) != 0; ) {
        if (kind == L_FILE || kind == L_LINK) {
            pkg_say(ui, "%s\n", path);
        }
    }
    free(list);
    return 0;
}
