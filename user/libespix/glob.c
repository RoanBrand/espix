/* glob(): a pattern walked a component at a time with fnmatch(); GNU's BRACE, TILDE, NOMAGIC, PERIOD and ONLYDIR too. */
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <glob.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char  **v;
    size_t  n, cap;
    bool    nomem;
} list_t;

typedef struct {
    int flags;
    int (*errfunc)(const char *, int);
    list_t out;
    bool aborted;
} ctx_t;

static void add(list_t *l, const char *a, const char *b)
{
    if (l->nomem) {
        return;
    }
    if (l->n == l->cap) {
        const size_t cap = l->cap ? l->cap * 2 : 16;
        char **const v = realloc(l->v, cap * sizeof(*v));
        if (v == NULL) {
            l->nomem = true;
            return;
        }
        l->v   = v;
        l->cap = cap;
    }
    const size_t la = strlen(a), lb = strlen(b);
    char *const s = malloc(la + lb + 1);
    if (s == NULL) {
        l->nomem = true;
        return;
    }
    memcpy(s, a, la);
    memcpy(s + la, b, lb + 1);
    l->v[l->n++] = s;
}

static bool has_magic(const char *s, size_t len, bool noescape)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\\' && !noescape && i + 1 < len) {
            i++;
        } else if (s[i] == '*' || s[i] == '?' || s[i] == '[') {
            return true;
        }
    }
    return false;
}

/* A literal component, its backslashes gone. */
static void unescape(char *d, const char *s, size_t len, bool noescape)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\\' && !noescape && i + 1 < len) {
            i++;
        }
        *d++ = s[i];
    }
    *d = '\0';
}

static bool is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void found(ctx_t *c, const char *path, bool want_dir)
{
    const bool dir = (want_dir || (c->flags & (GLOB_MARK | GLOB_ONLYDIR))) && is_dir(path);
    if ((want_dir || (c->flags & GLOB_ONLYDIR)) && !dir) {
        return;
    }
    add(&c->out, path, (dir && (want_dir || (c->flags & GLOB_MARK))) ? "/" : "");
}

/* dir is "" or ends in '/'; pat is what is left of the pattern, without leading slashes. */
static void walk(ctx_t *c, const char *dir, const char *pat)
{
    const bool  noescape = (c->flags & GLOB_NOESCAPE) != 0;
    const char *slash    = strchr(pat, '/');
    const size_t clen    = slash ? (size_t)(slash - pat) : strlen(pat);
    const char *rest     = slash;
    while (rest != NULL && *rest == '/') {
        rest++;
    }
    const size_t dlen = strlen(dir);

    if (!has_magic(pat, clen, noescape)) {
        char path[dlen + clen + 2];
        memcpy(path, dir, dlen);
        unescape(path + dlen, pat, clen, noescape);
        if (slash == NULL) {
            struct stat st;
            if (lstat(path, &st) == 0) {
                found(c, path, false);
            }
        } else if (*rest == '\0') {
            found(c, path, true);
        } else if (is_dir(path)) {
            strcat(path, "/");
            walk(c, path, rest);
        }
        return;
    }

    char comp[clen + 1];
    memcpy(comp, pat, clen);
    comp[clen] = '\0';
    DIR *const d = opendir(dlen ? dir : ".");
    if (d == NULL) {
        if ((c->errfunc != NULL && c->errfunc(dlen ? dir : ".", errno)) || (c->flags & GLOB_ERR)) {
            c->aborted = true;
        }
        return;
    }
    const int fl = (noescape ? FNM_NOESCAPE : 0) | ((c->flags & GLOB_PERIOD) ? 0 : FNM_PERIOD);
    for (struct dirent *e; !c->aborted && !c->out.nomem && (e = readdir(d)) != NULL;) {
        if (fnmatch(comp, e->d_name, fl) != 0) {
            continue;
        }
        char path[dlen + strlen(e->d_name) + 2];
        memcpy(path, dir, dlen);
        strcpy(path + dlen, e->d_name);
        if (slash == NULL) {
            found(c, path, false);
        } else if (is_dir(path)) {
            if (*rest == '\0') {
                found(c, path, true);
            } else {
                strcat(path, "/");
                walk(c, path, rest);
            }
        }
    }
    closedir(d);
}

static void start(ctx_t *c, const char *pat)
{
    if (*pat == '/') {
        while (*pat == '/') {
            pat++;
        }
        if (*pat == '\0') {
            add(&c->out, "/", "");
            return;
        }
        walk(c, "/", pat);
    } else if (*pat != '\0') {
        walk(c, "", pat);
    }
}

/* ~ and ~user, from HOME or the account. */
static void tilde(ctx_t *c, const char *pat)
{
    const char *slash = strchr(pat, '/');
    const size_t nlen = slash ? (size_t)(slash - pat - 1) : strlen(pat + 1);
    char name[nlen + 1];
    memcpy(name, pat + 1, nlen);
    name[nlen] = '\0';
    const char *home = NULL;
    if (nlen == 0) {
        home = getenv("HOME");
        if (home == NULL) {
            const struct passwd *pw = getpwuid(getuid());
            home = pw ? pw->pw_dir : NULL;
        }
    } else {
        const struct passwd *pw = getpwnam(name);
        home = pw ? pw->pw_dir : NULL;
    }
    if (home == NULL) {
        start(c, pat);
        return;
    }
    const char *tail = slash ? slash : "";
    char full[strlen(home) + strlen(tail) + 1];
    strcpy(full, home);
    strcat(full, tail);
    start(c, full);
}

static void one(ctx_t *c, const char *pat)
{
    if ((c->flags & GLOB_TILDE) && pat[0] == '~') {
        tilde(c, pat);
    } else {
        start(c, pat);
    }
}

/* {a,b}c is ac and bc, the first top-level brace at a time; a brace with no comma is literal. */
static void brace(ctx_t *c, const char *pat)
{
    const bool noescape = (c->flags & GLOB_NOESCAPE) != 0;
    for (const char *o = pat; *o != '\0'; o++) {
        if (*o == '\\' && !noescape && o[1] != '\0') {
            o++;
            continue;
        }
        if (*o != '{') {
            continue;
        }
        int depth = 0;
        bool comma = false;
        const char *e = o;
        for (; *e != '\0'; e++) {
            if (*e == '\\' && !noescape && e[1] != '\0') {
                e++;
            } else if (*e == '{') {
                depth++;
            } else if (*e == '}' && --depth == 0) {
                break;
            } else if (*e == ',' && depth == 1) {
                comma = true;
            }
        }
        if (*e != '}' || !comma) {
            continue;
        }
        const size_t pre = (size_t)(o - pat), post = strlen(e + 1);
        const char *alt = o + 1;
        depth = 0;
        for (const char *p = alt;; p++) {
            if (*p == '\\' && !noescape && p[1] != '\0') {
                p++;
                continue;
            }
            if (*p == '{') {
                depth++;
            } else if (*p == '}' && depth > 0) {
                depth--;
            } else if ((*p == ',' && depth == 0) || p == e) {
                const size_t alen = (size_t)(p - alt);
                char next[pre + alen + post + 1];
                memcpy(next, pat, pre);
                memcpy(next + pre, alt, alen);
                memcpy(next + pre + alen, e + 1, post + 1);
                brace(c, next);
                if (p == e) {
                    return;
                }
                alt = p + 1;
            }
        }
    }
    one(c, pat);
}

static int cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *g)
{
    ctx_t c = { .flags = flags, .errfunc = errfunc };
    if (!(flags & GLOB_APPEND)) {
        g->gl_pathc = 0;
        g->gl_pathv = NULL;
        if (!(flags & GLOB_DOOFFS)) {
            g->gl_offs = 0;
        }
    }
    if (flags & GLOB_BRACE) {
        brace(&c, pattern);
    } else {
        one(&c, pattern);
    }
    const bool magic = has_magic(pattern, strlen(pattern), (flags & GLOB_NOESCAPE) != 0);
    if (c.out.n == 0 && !c.aborted && !c.out.nomem &&
        ((flags & GLOB_NOCHECK) || ((flags & GLOB_NOMAGIC) && !magic))) {
        add(&c.out, pattern, "");
    }
    int r = c.out.nomem ? GLOB_NOSPACE : c.aborted ? GLOB_ABORTED : (c.out.n == 0) ? GLOB_NOMATCH : 0;
    if (r == 0) {
        if (!(flags & GLOB_NOSORT)) {
            qsort(c.out.v, c.out.n, sizeof(*c.out.v), cmp);
        }
        const size_t offs = g->gl_offs, have = g->gl_pathc;
        char **const v = realloc(g->gl_pathv, (offs + have + c.out.n + 1) * sizeof(*v));
        if (v == NULL) {
            r = GLOB_NOSPACE;
        } else {
            if (have == 0) {
                for (size_t i = 0; i < offs; i++) {
                    v[i] = NULL;
                }
            }
            memcpy(v + offs + have, c.out.v, c.out.n * sizeof(*v));
            v[offs + have + c.out.n] = NULL;
            g->gl_pathv = v;
            g->gl_pathc = have + c.out.n;
            c.out.n = 0;
        }
    }
    for (size_t i = 0; i < c.out.n; i++) {
        free(c.out.v[i]);
    }
    free(c.out.v);
    g->gl_flags = flags | (magic ? GLOB_MAGCHAR : 0);
    return r;
}

void globfree(glob_t *g)
{
    for (size_t i = 0; g->gl_pathv != NULL && i < g->gl_pathc; i++) {
        free(g->gl_pathv[g->gl_offs + i]);
    }
    free(g->gl_pathv);
    g->gl_pathv = NULL;
    g->gl_pathc = 0;
}
