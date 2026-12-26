/* The user and group database: /etc/passwd and /etc/group, a line an entry, its strings kept in the caller's buffer. */
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sys.h"

#define PW_FIELDS 7         /* name, x, uid, gid, gecos, home, shell */
#define GR_FIELDS 4         /* name, x, gid, members */
#define BUF_LEN   512

/* The next line of f with n fields, cut up in buf: 1, 0 at the end of the file, or ERANGE's negative. */
static int next_line(FILE *f, char *buf, size_t len, char **field, int n)
{
    while (fgets(buf, (int)len, f) != NULL) {
        const size_t used = strcspn(buf, "\n");
        if (buf[used] == '\0' && !feof(f)) {
            return -ERANGE;
        }
        buf[used] = '\0';
        char *p = buf;
        int got = 0;
        while (got < n && p != NULL) {
            field[got++] = strsep(&p, ":");
        }
        if (got == n && field[0][0] != '\0') {
            return 1;
        }
    }
    return 0;
}

static int pw_next(FILE *f, struct passwd *pw, char *buf, size_t len)
{
    char *s[PW_FIELDS];
    const int r = next_line(f, buf, len, s, PW_FIELDS);
    if (r > 0) {
        *pw = (struct passwd){ .pw_name = s[0], .pw_passwd = s[1], .pw_uid = (uid_t)strtoul(s[2], NULL, 10),
                               .pw_gid = (gid_t)strtoul(s[3], NULL, 10), .pw_gecos = s[4], .pw_dir = s[5],
                               .pw_shell = s[6] };
    }
    return r;
}

static int gr_next(FILE *f, struct group *gr, char *buf, size_t len)
{
    char *s[GR_FIELDS];
    const int r = next_line(f, buf, len, s, GR_FIELDS);
    if (r <= 0) {
        return r;
    }
    /* The members' array goes behind their names. */
    char *rest = s[3];
    size_t n = 1;
    for (const char *c = rest; *c != '\0'; c++) {
        n += *c == ',';
    }
    char **const mem = (char **)(((uintptr_t)(rest + strlen(rest) + 1) + sizeof(char *) - 1) & ~(sizeof(char *) - 1));
    if ((char *)(mem + n + 1) > buf + len) {
        return -ERANGE;
    }
    n = 0;
    while (rest != NULL && *rest != '\0') {
        mem[n++] = strsep(&rest, ",");
    }
    mem[n] = NULL;
    *gr = (struct group){ .gr_name = s[0], .gr_passwd = s[1], .gr_gid = (gid_t)strtoul(s[2], NULL, 10), .gr_mem = mem };
    return 1;
}

/* By name, or by id when name is NULL: 0 with *result NULL when there is none, or an errno. */
static int pw_find(const char *name, uid_t uid, struct passwd *pw, char *buf, size_t len, struct passwd **result)
{
    *result = NULL;
    FILE *const f = fopen("/etc/passwd", "r");
    if (f == NULL) {
        return errno;
    }
    int r;
    while ((r = pw_next(f, pw, buf, len)) > 0) {
        if ((name != NULL) ? strcmp(pw->pw_name, name) == 0 : pw->pw_uid == uid) {
            *result = pw;
            break;
        }
    }
    fclose(f);
    return (r < 0) ? -r : 0;
}

static int gr_find(const char *name, gid_t gid, struct group *gr, char *buf, size_t len, struct group **result)
{
    *result = NULL;
    FILE *const f = fopen("/etc/group", "r");
    if (f == NULL) {
        return errno;
    }
    int r;
    while ((r = gr_next(f, gr, buf, len)) > 0) {
        if ((name != NULL) ? strcmp(gr->gr_name, name) == 0 : gr->gr_gid == gid) {
            *result = gr;
            break;
        }
    }
    fclose(f);
    return (r < 0) ? -r : 0;
}

int getpwnam_r(const char *name, struct passwd *pwd, char *buf, size_t buflen, struct passwd **result)
{
    return pw_find(name, 0, pwd, buf, buflen, result);
}

int getpwuid_r(uid_t uid, struct passwd *pwd, char *buf, size_t buflen, struct passwd **result)
{
    return pw_find(NULL, uid, pwd, buf, buflen, result);
}

int getgrnam_r(const char *name, struct group *grp, char *buf, size_t buflen, struct group **result)
{
    return gr_find(name, 0, grp, buf, buflen, result);
}

int getgrgid_r(gid_t gid, struct group *grp, char *buf, size_t buflen, struct group **result)
{
    return gr_find(NULL, gid, grp, buf, buflen, result);
}

static struct passwd s_pw;
static char          s_pwbuf[BUF_LEN];
static struct group  s_gr;
static char          s_grbuf[BUF_LEN];

struct passwd *getpwnam(const char *name)
{
    struct passwd *r;
    errno = pw_find(name, 0, &s_pw, s_pwbuf, sizeof(s_pwbuf), &r);
    return r;
}

struct passwd *getpwuid(uid_t uid)
{
    struct passwd *r;
    errno = pw_find(NULL, uid, &s_pw, s_pwbuf, sizeof(s_pwbuf), &r);
    return r;
}

struct group *getgrnam(const char *name)
{
    struct group *r;
    errno = gr_find(name, 0, &s_gr, s_grbuf, sizeof(s_grbuf), &r);
    return r;
}

struct group *getgrgid(gid_t gid)
{
    struct group *r;
    errno = gr_find(NULL, gid, &s_gr, s_grbuf, sizeof(s_grbuf), &r);
    return r;
}

/* The whole database, an entry a call; what each file is at is its own. */
static FILE *s_pwf, *s_grf;

static bool all_open(FILE **f, const char *path)
{
    if (*f == NULL) {
        *f = fopen(path, "re");
    }
    return *f != NULL;
}

static void all_close(FILE **f)
{
    if (*f != NULL) {
        fclose(*f);
        *f = NULL;
    }
}

struct passwd *getpwent(void)
{
    return (all_open(&s_pwf, "/etc/passwd") && pw_next(s_pwf, &s_pw, s_pwbuf, sizeof(s_pwbuf)) > 0) ? &s_pw : NULL;
}

struct group *getgrent(void)
{
    return (all_open(&s_grf, "/etc/group") && gr_next(s_grf, &s_gr, s_grbuf, sizeof(s_grbuf)) > 0) ? &s_gr : NULL;
}

void setpwent(void) { all_close(&s_pwf); }
void endpwent(void) { all_close(&s_pwf); }
void setgrent(void) { all_close(&s_grf); }
void endgrent(void) { all_close(&s_grf); }

/* group first, then the others that name user; -1 when more than *ngroups, which becomes how many. */
int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups)
{
    struct group gr;
    char buf[BUF_LEN];
    const int room = *ngroups;
    int n = 0;

    if (n++ < room) {
        groups[0] = group;
    }
    FILE *const f = fopen("/etc/group", "r");
    while (f != NULL && gr_next(f, &gr, buf, sizeof(buf)) > 0) {
        for (char **m = gr.gr_mem; *m != NULL; m++) {
            if (strcmp(*m, user) == 0 && gr.gr_gid != group) {
                if (n++ < room) {
                    groups[n - 1] = gr.gr_gid;
                }
                break;
            }
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    *ngroups = n;
    return (n > room) ? -1 : n;
}

/* As glibc's: as many as the kernel holds, the rest left out. */
int initgroups(const char *user, gid_t group)
{
    gid_t list[ESPIX_SYS_NGROUPS_MAX];
    int n = ESPIX_SYS_NGROUPS_MAX;
    getgrouplist(user, group, list, &n);
    return setgroups((n < ESPIX_SYS_NGROUPS_MAX) ? n : ESPIX_SYS_NGROUPS_MAX, list);
}
