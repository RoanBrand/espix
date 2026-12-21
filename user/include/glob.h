/* POSIX glob(), with glibc's layout, flag values and extensions; libespix implements it (picolibc has only a header). */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct stat;

typedef struct {
    size_t gl_pathc;
    char **gl_pathv;
    size_t gl_offs;
    int    gl_flags;
    void (*gl_closedir)(void *);
    void *(*gl_readdir)(void *);
    void *(*gl_opendir)(const char *);
    int (*gl_lstat)(const char *, struct stat *);
    int (*gl_stat)(const char *, struct stat *);
} glob_t;

#define GLOB_ERR      0x0001
#define GLOB_MARK     0x0002
#define GLOB_NOSORT   0x0004
#define GLOB_DOOFFS   0x0008
#define GLOB_NOCHECK  0x0010
#define GLOB_APPEND   0x0020
#define GLOB_NOESCAPE 0x0040
#define GLOB_PERIOD   0x0080
#define GLOB_MAGCHAR  0x0100
#define GLOB_BRACE    0x0400
#define GLOB_NOMAGIC  0x0800
#define GLOB_TILDE    0x1000
#define GLOB_ONLYDIR  0x2000

#define GLOB_NOSPACE  1
#define GLOB_ABORTED  2
#define GLOB_NOMATCH  3
#define GLOB_NOSYS    4
#define GLOB_ABEND    GLOB_ABORTED

int  glob(const char *pattern, int flags, int (*errfunc)(const char *path, int err), glob_t *g);
void globfree(glob_t *g);

#ifdef __cplusplus
}
#endif
