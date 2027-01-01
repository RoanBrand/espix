/* Where packages come from: a list of addresses, each with the key that signs its index. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"

#include "espix_mem.h"
#include "pkg.h"

/* The source every board has, unless /etc/pkg/sources has a line with its name. */
static const pkg_src_t s_espix = {
    .name = "espix",
    .url  = "https://roanbrand.github.io/espix-packages",
    .key  = "",
};

/* A line is "name address key"; "name -" switches one off. */
int pkg_sources(pkg_src_t *v, int max)
{
    char  line[320];
    int   n     = 0;
    bool  named = false;
    FILE *f     = fopen(PKG_SOURCES, "r");

    if (f == NULL && access(PKG_SOURCES, F_OK) == 0) {
        return 0;                       /* not the built-in one in place of what it says */
    }
    while (f != NULL && n < max && fgets(line, sizeof(line), f) != NULL) {
        pkg_src_t s = { 0 };
        if (line[strspn(line, " \t")] == '#' || sscanf(line, "%31s %199s %63s", s.name, s.url, s.key) < 2 ||
            strspn(s.name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(s.name)) {
            continue;
        }
        named = named || strcmp(s.name, s_espix.name) == 0;
        if (strcmp(s.url, "-") != 0) {
            v[n++] = s;
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    if (!named && n < max) {
        v[n++] = s_espix;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* minisign                                                            */
/* ------------------------------------------------------------------ */

/* Exactly n bytes from base64 that ends with the line. */
static bool from_base64(const char *s, uint8_t *out, size_t n)
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t bits = 0;
    int      have = 0;
    size_t   got  = 0;

    for (; *s != '\0' && *s != '\n' && *s != '\r' && *s != '='; s++) {
        const char *const d = strchr(digits, *s);
        if (d == NULL || got > n) {
            return false;
        }
        bits  = bits << 6 | (uint32_t)(d - digits);
        have += 6;
        if (have >= 8) {
            have -= 8;
            if (got < n) {
                out[got] = (uint8_t)(bits >> have);
            }
            got++;
        }
    }
    return got == n;
}

/* The four lines of a signature: a comment, the signature, a comment that is signed too, and its signature. */
typedef struct {
    uint8_t sig[74];            /* "ED", the key's number, and the signature of the file's BLAKE2b */
    uint8_t all[64];            /* of the signature and the comment */
    char   *comment;
} minisig_t;

static bool minisig_read(minisig_t *m, char *text)
{
    char *line[4];

    for (int i = 0; i < 4; i++) {
        line[i] = text;
        text += strcspn(text, "\n");
        if (*text == '\0' && i < 3) {
            return false;
        }
        if (*text != '\0') {
            *text++ = '\0';
        }
        line[i][strcspn(line[i], "\r")] = '\0';
    }
    static const char trusted[] = "trusted comment: ";
    m->comment = line[2] + sizeof(trusted) - 1;
    return strncmp(line[2], trusted, sizeof(trusted) - 1) == 0 && from_base64(line[1], m->sig, sizeof(m->sig)) &&
           from_base64(line[3], m->all, sizeof(m->all));
}

static int64_t comment_time(const char *comment)
{
    const char *const t = strstr(comment, "timestamp:");

    return (t != NULL) ? strtoll(t + 10, NULL, 10) : 0;
}

static bool blake2b_file(const char *path, uint8_t hash[64])
{
    FILE *const f   = fopen(path, "rb");
    struct { crypto_blake2b_ctx c; uint8_t buf[2048]; } *const w = espix_any_malloc(sizeof(*w));
    bool        ok  = f != NULL && w != NULL;

    if (ok) {
        size_t n;
        crypto_blake2b_init(&w->c, 64);
        while ((n = fread(w->buf, 1, sizeof(w->buf), f)) > 0) {
            crypto_blake2b_update(&w->c, w->buf, n);
        }
        ok = !ferror(f);
        crypto_blake2b_final(&w->c, hash);
    }
    if (f != NULL) {
        fclose(f);
    }
    free(w);
    return ok;
}

/* A web server's caches renew the index and its signature one after the other. */
#define WRONG "its signature is wrong; if new packages have just come out, try again in ten minutes"

int64_t pkg_verify(const char *path, const char *sig_path, const char *key, const char **why)
{
    uint8_t   pub[42], hash[64];
    minisig_t m;
    char     *text = pkg_read_file(sig_path, 4096);

    *why = (text == NULL || !minisig_read(&m, text))                     ? "its signature cannot be read"
         : (!from_base64(key, pub, sizeof(pub)) || memcmp(pub, "Ed", 2)) ? "the source has no key, or not one of minisign's"
         : (memcmp(m.sig, "ED", 2) != 0)                                 ? "its signature is of a kind this pkg does not know"
         : (memcmp(m.sig + 2, pub + 2, 8) != 0)                          ? "it is signed with another key"
         : !blake2b_file(path, hash)                                     ? "it cannot be read"
         : (crypto_ed25519_check(m.sig + 10, pub + 10, hash, 64) != 0)   ? WRONG
                                                                         : NULL;
    int64_t when = -1;
    if (*why == NULL) {
        /* The comment's signature is over the signature and the comment. */
        const size_t n   = strlen(m.comment);
        uint8_t     *all = espix_any_malloc(64 + n);
        if (all == NULL) {
            *why = "out of memory";
        } else {
            memcpy(all, m.sig + 10, 64);
            memcpy(all + 64, m.comment, n);
            *why = (crypto_ed25519_check(m.all, pub + 10, all, 64 + n) != 0) ? WRONG : NULL;
            free(all);
        }
        when = (*why == NULL) ? comment_time(m.comment) : -1;
    }
    free(text);
    return when;
}

/* ------------------------------------------------------------------ */
/* Indexes                                                             */
/* ------------------------------------------------------------------ */

static void list_path(char out[PKG_PATH_MAX], const pkg_src_t *s, const char *ext)
{
    snprintf(out, PKG_PATH_MAX, PKG_LISTS "/%s%s", s->name, ext);
}

static int update_one(const espix_pkg_ui_t *ui, const pkg_src_t *s)
{
    char        url[300], err[160], list[PKG_PATH_MAX], sig[PKG_PATH_MAX], list_new[PKG_PATH_MAX], sig_new[PKG_PATH_MAX];
    const char *why = NULL;

    list_path(list, s, ".gz");
    list_path(sig, s, ".sig");
    list_path(list_new, s, ".gz.new");
    list_path(sig_new, s, ".sig.new");
    if (s->key[0] == '\0') {
        return pkg_fail(ui, "%s: no key for it in " PKG_SOURCES, s->name);
    }

    snprintf(url, sizeof(url), "%s/%s/Packages.gz.minisig", s->url, pkg_arch());
    bool ok = pkg_os_fetch(ui, url, sig_new, NULL, err, sizeof(err));
    snprintf(url, sizeof(url), "%s/%s/Packages.gz", s->url, pkg_arch());
    ok = ok && pkg_os_fetch(ui, url, list_new, NULL, err, sizeof(err));

    const int64_t when = ok ? pkg_verify(list_new, sig_new, s->key, &why) : -1;
    char         *text = (when >= 0) ? pkg_read_file(sig, 4096) : NULL;
    minisig_t     old;
    if (!ok) {
        why = err;
    } else if (text != NULL && minisig_read(&old, text) && comment_time(old.comment) > when) {
        why = "its index is older than the one that is here";
    } else if (why == NULL && (rename(list_new, list) != 0 || rename(sig_new, sig) != 0)) {
        why = "its index cannot be written";
    }
    free(text);
    unlink(list_new);
    unlink(sig_new);
    return (why != NULL) ? pkg_fail(ui, "%s: %s", s->name, why) : 0;
}

/* A packed text, whole. */
static char *read_packed(const char *path, const char **why)
{
    FILE *const f = fopen(path, "rb");

    *why = "there is none";
    if (f == NULL) {
        return NULL;
    }
    espix_gunzip_t *const z = espix_gunzip_new(f);
    const size_t          n = (z != NULL) ? espix_gunzip_size(z) : 0;
    char *const           t = (z != NULL && n <= PKG_INDEX_MAX) ? espix_any_malloc(n + 1) : NULL;

    *why = (t == NULL) ? "it is too large" : "it is damaged";
    const bool ok = t != NULL && espix_gunzip_read(z, t, n) == (ssize_t)n && espix_gunzip_read(z, t + n, 1) == 0;
    espix_gunzip_free(z);
    fclose(f);
    if (!ok) {
        free(t);
        return NULL;
    }
    t[n] = '\0';
    return t;
}

bool pkg_load_indexes(const espix_pkg_ui_t *ui, pkg_list_t *l, pkg_src_t *src, int nsrc)
{
    int got = 0;

    for (int i = 0; i < nsrc; i++) {
        char        path[PKG_PATH_MAX];
        const char *why;
        list_path(path, &src[i], ".gz");
        char *const text = read_packed(path, &why);
        if (text == NULL) {
            if (access(path, F_OK) == 0) {
                pkg_fail(ui, "%s: its index cannot be used: %s", src[i].name, why);
            }
            continue;
        }
        if (!pkg_parse(l, text, &src[i], &why)) {
            pkg_fail(ui, "%s: its index cannot be used: %s", src[i].name, why);
            continue;
        }
        got++;
    }
    if (got == 0) {
        pkg_fail(ui, "no index of packages is here: sudo pkg update");
    }
    return got > 0;
}

int espix_pkg_update(const espix_pkg_ui_t *ui)
{
    pkg_src_t *const src = espix_any_calloc(PKG_SRC_MAX, sizeof(*src));
    int              rc  = 1;

    if (src == NULL) {
        return pkg_fail(ui, "out of memory");
    }
    if (!pkg_os_lock()) {
        pkg_fail(ui, "another pkg is at work");
    } else {
        mkdir(PKG_DIR, 0755);
        if (mkdir(PKG_LISTS, 0755) != 0 && access(PKG_LISTS, W_OK) != 0) {
            pkg_fail(ui, PKG_LISTS ": cannot be written");
        } else {
            const int n = pkg_sources(src, PKG_SRC_MAX);
            rc = 0;
            for (int i = 0; i < n && !ui->stopping(ui->ctx); i++) {
                rc |= update_one(ui, &src[i]);
            }
        }
        pkg_os_unlock();
    }

    if (rc == 0) {
        pkg_list_t l = { 0 };
        const int  n = pkg_sources(src, PKG_SRC_MAX);
        rc = !pkg_load_indexes(ui, &l, src, n);
        if (rc == 0) {
            pkg_say(ui, "%d package%s to choose from\n", l.n, (l.n == 1) ? "" : "s");
        }
        pkg_list_free(&l);
    }
    free(src);
    return rc;
}
