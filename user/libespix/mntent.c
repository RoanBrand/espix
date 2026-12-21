/* The mount table as glibc reads it: one struct mntent a line of /proc/mounts or /etc/fstab. */
#include <mntent.h>
#include <stdio.h>
#include <string.h>

FILE *setmntent(const char *path, const char *mode)
{
    return fopen(path, mode);
}

int endmntent(FILE *f)
{
    if (f != NULL) {
        fclose(f);
    }
    return 1;
}

/* A field, its \040-style octal escapes decoded in place. */
static char *field(char **p)
{
    char *s = *p + strspn(*p, " \t");
    if (*s == '\0') {
        return NULL;
    }
    char *e = s + strcspn(s, " \t\n");
    *p = (*e != '\0') ? e + 1 : e;
    *e = '\0';
    char *w = s;
    for (char *r = s; *r != '\0'; r++) {
        if (r[0] == '\\' && r[1] >= '0' && r[1] <= '7' && r[2] >= '0' && r[2] <= '7' && r[3] >= '0' && r[3] <= '7') {
            *w++ = (char)((r[1] - '0') << 6 | (r[2] - '0') << 3 | (r[3] - '0'));
            r += 3;
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
    return s;
}

struct mntent *getmntent_r(FILE *f, struct mntent *m, char *buf, int len)
{
    while (fgets(buf, len, f) != NULL) {
        char *p = buf + strspn(buf, " \t");
        if (*p == '#' || *p == '\n' || *p == '\0') {
            continue;
        }
        m->mnt_fsname = field(&p);
        m->mnt_dir    = field(&p);
        m->mnt_type   = field(&p);
        m->mnt_opts   = field(&p);
        if (m->mnt_dir == NULL) {
            continue;
        }
        if (m->mnt_type == NULL) {
            m->mnt_type = "";
        }
        if (m->mnt_opts == NULL) {
            m->mnt_opts = "";
        }
        m->mnt_freq = m->mnt_passno = 0;
        sscanf(p, "%d %d", &m->mnt_freq, &m->mnt_passno);
        return m;
    }
    return NULL;
}

struct mntent *getmntent(FILE *f)
{
    static struct mntent m;
    static char buf[512];
    return getmntent_r(f, &m, buf, sizeof(buf));
}

int addmntent(FILE *f, const struct mntent *m)
{
    return fprintf(f, "%s %s %s %s %d %d\n", m->mnt_fsname, m->mnt_dir, m->mnt_type, m->mnt_opts,
                   m->mnt_freq, m->mnt_passno) < 0;
}

char *hasmntopt(const struct mntent *m, const char *opt)
{
    const size_t n = strlen(opt);
    for (char *p = m->mnt_opts; p != NULL && *p != '\0';) {
        if (strncmp(p, opt, n) == 0 && (p[n] == '\0' || p[n] == ',' || p[n] == '=')) {
            return p;
        }
        p = strchr(p, ',');
        p = (p != NULL) ? p + 1 : NULL;
    }
    return NULL;
}
