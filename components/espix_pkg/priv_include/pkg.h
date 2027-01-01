/* Internal to espix_pkg. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "espix_gz.h"
#include "espix_pkg.h"

#define PKG_DIR       "/var/lib/pkg"
#define PKG_INSTALLED PKG_DIR "/installed"      /* a directory for each package */
#define PKG_NEW       PKG_DIR "/new"            /* the one being put in */
#define PKG_LISTS     PKG_DIR "/lists"          /* each source's index */
#define PKG_SOURCES   "/etc/pkg/sources"

#define PKG_NAME_MAX  64
#define PKG_PATH_MAX  128
#define PKG_TMP_EXT   ".pkgnew"
#define PKG_TEXT_MAX  (16 * 1024)       /* a control file */
#define PKG_INDEX_MAX (512 * 1024)
#define PKG_SRC_MAX   8

/* ---- index.c: control files, versions and needs ------------------ */

typedef struct pkg_src pkg_src_t;

typedef struct {
    const char *name, *version, *arch;
    const char *depends, *conflicts, *provides;
    const char *summary, *more;         /* the description's first line, and the rest as it is in the file */
    const char *homepage, *license;
    const char *file, *sha256;          /* an index's */
    unsigned    size, kb;               /* of the .deb; of its files */
    const pkg_src_t *src;               /* NULL: installed, or a file */
    bool        essential, unfinished;
} pkg_t;

typedef struct {
    pkg_t *v;
    int    n, cap;
    char  *text[PKG_SRC_MAX + 64];      /* what the strings point into */
    int    texts;
} pkg_list_t;

/* Takes `text` over, whatever it returns: false, with *why, at the first stanza it cannot read. */
bool pkg_parse(pkg_list_t *l, char *text, const pkg_src_t *src, const char **why);
pkg_t *pkg_add(pkg_list_t *l);          /* an empty one; NULL without memory */
void pkg_list_free(pkg_list_t *l);

bool pkg_name_ok(const char *name);
bool pkg_version_ok(const char *v);
int  pkg_version_cmp(const char *a, const char *b);     /* < 0, 0 or > 0, in Debian's order */

const pkg_t *pkg_find(const pkg_list_t *l, const char *name);
/* The newest of that name for this board. */
const pkg_t *pkg_newest(const pkg_list_t *l, const char *name, const char *arch);

/*
 * What to install for `want`, needs first, into order[]: how many, or -1 with the reason in err. `have` is
 * what is installed, and the board itself; `from` is where needs are looked up.
 */
int pkg_plan(const pkg_list_t *have, const pkg_list_t *from, const char *arch, const pkg_t *const *want, int n,
             const pkg_t **order, int max, char *err, size_t err_len);
/* Whether the rest still has what it needs without names[]. */
bool pkg_can_go(const pkg_list_t *have, char *const *names, int n, char *err, size_t err_len);

/* ---- deb.c: a .deb, and the tar files in it ----------------------- */

typedef struct {
    FILE  *f;
    long   control_at, data_at;
    size_t control_len, data_len;
} pkg_deb_t;

typedef struct {
    char     type;                      /* '0' a file, '2' a link, '5' a directory */
    char     path[PKG_PATH_MAX];        /* from the root, without a slash at its end */
    char     link[PKG_PATH_MAX];
    unsigned mode, uid, gid;
    size_t   size;
} pkg_entry_t;

typedef struct {
    espix_gunzip_t *z;
    size_t          left, pad;          /* of the entry that is being read */
    const char     *why;
} pkg_tar_t;

const char *pkg_deb_open(pkg_deb_t *d, const char *path);       /* NULL, or what is wrong with it */
void pkg_deb_close(pkg_deb_t *d);
bool pkg_tar_open(pkg_tar_t *t, const pkg_deb_t *d, bool control);
int  pkg_tar_next(pkg_tar_t *t, pkg_entry_t *e);                /* 1, 0 at a sound end, or -1 with t->why */
ssize_t pkg_tar_read(pkg_tar_t *t, void *buf, size_t len);      /* of this entry; 0 at its end, -1 with t->why */
void pkg_tar_close(pkg_tar_t *t);

/* ---- source.c: where packages come from --------------------------- */

struct pkg_src {
    char name[32];
    char url[200];                      /* or a directory */
    char key[64];                       /* minisign's public key */
};

int  pkg_sources(pkg_src_t *v, int max);
/* Every source's index, as it was at the last update. */
bool pkg_load_indexes(const espix_pkg_ui_t *ui, pkg_list_t *l, pkg_src_t *src, int nsrc);
/* minisign's signature of a file: its time, or -1 with the reason. */
int64_t pkg_verify(const char *path, const char *sig_path, const char *key, const char **why);

/* ---- install.c ----------------------------------------------------- */

/* The part of an installation after `ready`, when a cut left it: files only, no scripts. */
void pkg_finish_cut(void);

/* ---- os.c: what differs between a board and the PC the tests run on ---- */

const char *pkg_arch(void);
bool pkg_board(pkg_list_t *l);          /* the board as a package: what it has is what it provides */
int  pkg_os_lstat(const char *path, uint32_t *mode, bool *kernels);     /* 0, or -1 */
int  pkg_os_symlink(const char *target, const char *path);
bool pkg_os_attrs(const char *path, unsigned mode, unsigned uid, unsigned gid, bool link);
uint64_t pkg_os_free(void);             /* bytes of / */
bool pkg_os_sha256(const char *path, char out[65]);
bool pkg_os_fetch(const espix_pkg_ui_t *ui, const char *url, const char *path, const char *sha256, char *err, size_t len);
const char *pkg_os_cache(size_t size);  /* a directory with room for a download */
void pkg_os_log(const char *text);
typedef enum { PKG_UNIT_NEW, PKG_UNIT_CHANGED, PKG_UNIT_GOES } pkg_unit_t;
void pkg_os_unit(const espix_pkg_ui_t *ui, const char *name, pkg_unit_t what);      /* a service, by its file's name */
void pkg_os_reread_units(void);
bool pkg_os_lock(void);                 /* false when another pkg is at work */
void pkg_os_unlock(void);

void pkg_say(const espix_pkg_ui_t *ui, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  pkg_fail(const espix_pkg_ui_t *ui, const char *fmt, ...) __attribute__((format(printf, 2, 3)));     /* 1 */
char *pkg_read_file(const char *path, size_t max);      /* with a NUL; NULL when there is none */
