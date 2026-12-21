/* The mount table as Linux's libc reads it: /proc/mounts, one struct mntent a line. */
#pragma once

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOUNTED  "/proc/mounts"
#ifndef _PATH_MOUNTED
#define _PATH_MOUNTED MOUNTED
#endif
#define MNTTAB   "/etc/fstab"
#ifndef _PATH_MNTTAB
#define _PATH_MNTTAB MNTTAB
#endif

#define MNTTYPE_IGNORE "ignore"
#define MNTTYPE_NFS    "nfs"
#define MNTTYPE_SWAP   "swap"
#define MNTOPT_DEFAULTS "defaults"
#define MNTOPT_RO      "ro"
#define MNTOPT_RW      "rw"
#define MNTOPT_SUID    "suid"
#define MNTOPT_NOSUID  "nosuid"
#define MNTOPT_NOAUTO  "noauto"

struct mntent {
    char *mnt_fsname;
    char *mnt_dir;
    char *mnt_type;
    char *mnt_opts;
    int   mnt_freq;
    int   mnt_passno;
};

FILE          *setmntent(const char *path, const char *mode);
struct mntent *getmntent(FILE *f);
struct mntent *getmntent_r(FILE *f, struct mntent *m, char *buf, int len);
int            addmntent(FILE *f, const struct mntent *m);
int            endmntent(FILE *f);
char          *hasmntopt(const struct mntent *m, const char *opt);

#ifdef __cplusplus
}
#endif
