/* A .deb: an ar file with two packed tar files in it, control.tar.gz and data.tar.gz. */
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

#include "pkg.h"

#define AR_HEAD  60
#define BLOCK    512
#define FILE_MAX (64u << 20)

/* ------------------------------------------------------------------ */
/* ar                                                                  */
/* ------------------------------------------------------------------ */

/* A decimal or octal number in a field padded with blanks; false for anything else. */
static bool number(const char *s, size_t n, unsigned base, size_t *out)
{
    size_t v = 0, i = 0;

    while (i < n && s[i] == ' ') { i++; }
    const size_t first = i;
    for (; i < n && s[i] >= '0' && s[i] < (char)('0' + base); i++) {
        if (v > (UINT32_MAX - base) / base) {
            return false;
        }
        v = v * base + (size_t)(s[i] - '0');
    }
    const bool any = i > first;
    while (i < n && (s[i] == ' ' || s[i] == '\0')) { i++; }
    *out = v;
    return any && i == n;
}

static const char *deb_scan(pkg_deb_t *d, size_t len)
{
    char head[AR_HEAD];
    long at = 8;

    if (fread(head, 1, 8, d->f) != 8 || memcmp(head, "!<arch>\n", 8) != 0) {
        return "not a package";
    }
    for (int i = 0; (size_t)at + AR_HEAD <= len && d->data_at == 0; i++) {
        size_t n;

        if (fseek(d->f, at, SEEK_SET) != 0 || fread(head, 1, AR_HEAD, d->f) != AR_HEAD ||
            memcmp(head + 58, "`\n", 2) != 0 || !number(head + 48, 10, 10, &n) || n > len - (size_t)at - AR_HEAD) {
            return "damaged, or cut off";
        }
        at += AR_HEAD;
        head[16] = '\0';
        head[strcspn(head, " /")] = '\0';
        if (i == 0) {
            char v[2];
            if (strcmp(head, "debian-binary") != 0 || fread(v, 1, 2, d->f) != 2 || memcmp(v, "2.", 2) != 0) {
                return "not a package this pkg can read";
            }
        } else if (strcmp(head, "control.tar.gz") == 0) {
            d->control_at  = at;
            d->control_len = n;
        } else if (strcmp(head, "data.tar.gz") == 0) {
            d->data_at  = at;
            d->data_len = n;
        } else if (strncmp(head, "control.tar", 11) == 0 || strncmp(head, "data.tar", 8) == 0) {
            return "not packed with gzip (dpkg-deb -Zgzip)";
        }
        at += (long)(n + (n & 1));
    }
    return (d->control_at == 0 || d->data_at == 0) ? "damaged, or cut off" : NULL;
}

const char *pkg_deb_open(pkg_deb_t *d, const char *path)
{
    struct stat st;

    memset(d, 0, sizeof(*d));
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || (d->f = fopen(path, "rb")) == NULL) {
        return "no such file";
    }
    const char *const why = deb_scan(d, (size_t)st.st_size);
    if (why != NULL) {
        pkg_deb_close(d);
    }
    return why;
}

void pkg_deb_close(pkg_deb_t *d)
{
    if (d->f != NULL) {
        fclose(d->f);
        d->f = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* tar                                                                 */
/* ------------------------------------------------------------------ */

bool pkg_tar_open(pkg_tar_t *t, const pkg_deb_t *d, bool control)
{
    memset(t, 0, sizeof(*t));
    t->z = espix_gunzip_new_part(d->f, control ? d->control_at : d->data_at, control ? d->control_len : d->data_len);
    return t->z != NULL;
}

void pkg_tar_close(pkg_tar_t *t)
{
    espix_gunzip_free(t->z);
    t->z = NULL;
}

static int bad(pkg_tar_t *t, const char *why)
{
    t->why = why;
    return -1;
}

static bool take(pkg_tar_t *t, void *buf, size_t n)
{
    return espix_gunzip_read(t->z, buf, n) == (ssize_t)n;
}

static bool skip(pkg_tar_t *t, size_t n)
{
    char buf[256];

    for (size_t k; n > 0; n -= k) {
        k = MIN(n, sizeof(buf));
        if (!take(t, buf, k)) {
            return false;
        }
    }
    return true;
}

/* "./bin/x/" is "/bin/x". False for a name that leads out of the root, or that no file should have. */
static bool clean_path(char *out, const char *in)
{
    size_t n = 0;

    for (const char *p = in; ; ) {
        p += strspn(p, "/");
        const size_t k = strcspn(p, "/");
        if (k == 0) {
            break;
        }
        if (k == 2 && p[0] == '.' && p[1] == '.') {
            return false;
        }
        if (!(k == 1 && p[0] == '.')) {
            for (size_t i = 0; i < k; i++) {
                if ((unsigned char)p[i] < ' ' || p[i] == 0x7F) {
                    return false;
                }
            }
            if (n + 1 + k + sizeof(PKG_TMP_EXT) > PKG_PATH_MAX) {
                return false;
            }
            out[n++] = '/';
            memcpy(out + n, p, k);
            n += k;
        }
        p += k;
    }
    out[n] = '\0';
    /* /usr/bin is /bin on espix: one name for a file, whichever the package has. */
    if (strncmp(out, "/usr/bin", 8) == 0 && (out[8] == '/' || out[8] == '\0')) {
        memmove(out, out + 4, n - 4 + 1);
    }
    return true;
}

/* A name longer than a header has room for, in an entry of its own before the one it is for (GNU tar). */
static bool long_name(pkg_tar_t *t, size_t size, char *out, size_t cap)
{
    if (size == 0 || size > cap || !take(t, out, size) || !skip(t, -size & (BLOCK - 1))) {
        return false;
    }
    out[size - 1] = '\0';
    return true;
}

int pkg_tar_next(pkg_tar_t *t, pkg_entry_t *e)
{
    char h[BLOCK], name[PKG_PATH_MAX * 2], link[PKG_PATH_MAX];
    bool named = false, linked = false;

    if (!skip(t, t->left + t->pad)) {
        return bad(t, "damaged, or cut off");
    }
    t->left = t->pad = 0;

    for (;;) {
        size_t   sum, mode, uid, gid, size;
        unsigned have = 0;
        bool     zero = true;

        if (!take(t, h, BLOCK)) {
            return bad(t, "damaged, or cut off");
        }
        for (int i = 0; i < BLOCK; i++) {
            zero  = zero && h[i] == 0;
            have += (i >= 148 && i < 156) ? ' ' : (unsigned char)h[i];
        }
        if (zero) {
            /* To the end of the packed data, where its checksum is. */
            ssize_t n;
            while ((n = espix_gunzip_read(t->z, h, BLOCK)) > 0) {
            }
            return (n < 0) ? bad(t, "damaged: its checksum is wrong") : 0;
        }
        if (!number(h + 148, 8, 8, &sum) || sum != have) {
            return bad(t, "damaged: a header's checksum is wrong");
        }
        if (!number(h + 100, 8, 8, &mode) || !number(h + 108, 8, 8, &uid) || !number(h + 116, 8, 8, &gid) ||
            !number(h + 124, 12, 8, &size) || size > FILE_MAX) {
            return bad(t, "a header that cannot be read");
        }

        const char type = (h[156] == '\0') ? '0' : h[156];
        if (type == 'L') {
            named = long_name(t, size, name, sizeof(name));
            if (!named) {
                return bad(t, "a name that is too long");
            }
            continue;
        }
        if (type == 'K') {
            linked = long_name(t, size, link, sizeof(link));
            if (!linked) {
                return bad(t, "a link that is too long");
            }
            continue;
        }
        if (type != '0' && type != '2' && type != '5') {
            return bad(t, "something that is no file, link or directory");
        }
        if (type != '0' && size != 0) {
            return bad(t, "a header that cannot be read");
        }
        if (!named) {
            const bool ustar = memcmp(h + 257, "ustar\0", 6) == 0 && h[345] != '\0';
            snprintf(name, sizeof(name), "%.155s%s%.100s", ustar ? h + 345 : "", ustar ? "/" : "", h);
        }
        if (!linked) {
            snprintf(link, sizeof(link), "%.100s", h + 157);
        }
        if (!clean_path(e->path, name)) {
            return bad(t, "a name that is not allowed");
        }
        if (type == '2' && link[0] == '\0') {
            return bad(t, "a link to nothing");
        }
        memcpy(e->link, link, sizeof(link));
        e->type = type;
        e->mode = (unsigned)mode & 07777;
        e->uid  = (unsigned)uid;
        e->gid  = (unsigned)gid;
        e->size = size;
        t->left = size;
        t->pad  = -size & (BLOCK - 1);
        return 1;
    }
}

ssize_t pkg_tar_read(pkg_tar_t *t, void *buf, size_t len)
{
    const size_t n = MIN(len, t->left);

    if (n > 0 && !take(t, buf, n)) {
        return bad(t, "damaged, or cut off");
    }
    t->left -= n;
    return (ssize_t)n;
}
