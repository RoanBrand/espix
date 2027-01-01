/* Control files and indexes, Debian's order of versions, and which packages a wish needs. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "espix_mem.h"
#include "pkg.h"

#define PLAN_MAX 64             /* packages in one go */

/* ------------------------------------------------------------------ */
/* Names and versions                                                  */
/* ------------------------------------------------------------------ */

bool pkg_name_ok(const char *name)
{
    const size_t n = strlen(name);

    return n >= 2 && n < PKG_NAME_MAX && isalnum((unsigned char)name[0]) &&
           strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789+-.") == n;
}

bool pkg_version_ok(const char *v)
{
    const size_t n = strlen(v);

    return n > 0 && n < PKG_NAME_MAX && isdigit((unsigned char)v[0]) &&
           strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.+-~:") == n;
}

/* Before everything a ~, then the end, then letters, then the rest. */
static int rank(const char *p, const char *end)
{
    return (p == end || isdigit((unsigned char)*p)) ? 0
         : (*p == '~')                              ? -1
         : isalpha((unsigned char)*p)               ? (unsigned char)*p
                                                    : (unsigned char)*p + 256;
}

/* One part of a version: text and numbers in turn, the numbers by their value. */
static int part_cmp(const char *a, const char *a_end, const char *b, const char *b_end)
{
    while (a < a_end || b < b_end) {
        while ((a < a_end && !isdigit((unsigned char)*a)) || (b < b_end && !isdigit((unsigned char)*b))) {
            const int d = rank(a, a_end) - rank(b, b_end);
            if (d != 0) {
                return d;
            }
            a += a < a_end;
            b += b < b_end;
        }
        while (a < a_end && *a == '0') { a++; }
        while (b < b_end && *b == '0') { b++; }
        const char *const a0 = a, *const b0 = b;
        while (a < a_end && isdigit((unsigned char)*a)) { a++; }
        while (b < b_end && isdigit((unsigned char)*b)) { b++; }
        const int longer = (int)((a - a0) - (b - b0));
        const int d      = (longer != 0) ? longer : memcmp(a0, b0, (size_t)(a - a0));
        if (d != 0) {
            return d;
        }
    }
    return 0;
}

int pkg_version_cmp(const char *a, const char *b)
{
    const char *const ac = strchr(a, ':'), *const bc = strchr(b, ':');
    const int d = part_cmp(a, (ac != NULL) ? ac : a, b, (bc != NULL) ? bc : b);
    if (d != 0) {
        return d;
    }
    a = (ac != NULL) ? ac + 1 : a;
    b = (bc != NULL) ? bc + 1 : b;

    const char *const ar = strrchr(a, '-'), *const br = strrchr(b, '-');
    const char *const ae = a + strlen(a), *const be = b + strlen(b);
    const int u = part_cmp(a, (ar != NULL) ? ar : ae, b, (br != NULL) ? br : be);
    return (u != 0) ? u : part_cmp((ar != NULL) ? ar + 1 : ae, ae, (br != NULL) ? br + 1 : be, be);
}

/* ------------------------------------------------------------------ */
/* Control files                                                       */
/* ------------------------------------------------------------------ */

pkg_t *pkg_add(pkg_list_t *l)
{
    if (l->n == l->cap) {
        const int cap = (l->cap == 0) ? 16 : l->cap * 2;
        pkg_t *const v = espix_any_realloc(l->v, (size_t)cap * sizeof(*v));
        if (v == NULL) {
            return NULL;
        }
        l->v   = v;
        l->cap = cap;
    }
    memset(&l->v[l->n], 0, sizeof(l->v[0]));
    return &l->v[l->n++];
}

void pkg_list_free(pkg_list_t *l)
{
    for (int i = 0; i < l->texts; i++) {
        free(l->text[i]);
    }
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static void set_field(pkg_t *p, const char *name, char *value, char *more)
{
    const struct { const char *name; const char **to; } text[] = {
        { "Package", &p->name }, { "Version", &p->version }, { "Architecture", &p->arch }, { "Depends", &p->depends },
        { "Conflicts", &p->conflicts }, { "Provides", &p->provides }, { "Homepage", &p->homepage },
        { "License", &p->license }, { "Filename", &p->file }, { "SHA256", &p->sha256 },
    };

    for (size_t i = 0; i < sizeof(text) / sizeof(text[0]); i++) {
        if (strcasecmp(name, text[i].name) == 0) {
            *text[i].to = value;
            return;
        }
    }
    if (strcasecmp(name, "Description") == 0) {
        p->summary = value;
        p->more    = more;
    } else if (strcasecmp(name, "Size") == 0) {
        p->size = (unsigned)strtoul(value, NULL, 10);
    } else if (strcasecmp(name, "Installed-Size") == 0) {
        p->kb = (unsigned)strtoul(value, NULL, 10);
    } else if (strcasecmp(name, "Essential") == 0) {
        p->essential = strcasecmp(value, "yes") == 0;
    }
}

/* One stanza, cut up in place. Lines that go on are joined into one, but a description's. */
static const char *parse_stanza(pkg_t *p, char *s)
{
    while (*s != '\0') {
        char *const colon = strpbrk(s, ":\n");
        if (colon == NULL || *colon == '\n' || colon == s) {
            return "a line that is no field";
        }
        *colon = '\0';
        char *value = colon + 1, *end = value + strcspn(value, "\n"), *more = NULL;
        const bool words = strcasecmp(s, "Description") != 0;

        while (*end == '\n' && (end[1] == ' ' || end[1] == '\t')) {
            if (words) {
                *end = ' ';
            } else if (more == NULL) {
                *end = '\0';
                more = end + 1;
            }
            end += 1 + strcspn(end + 1, "\n");
        }
        char *const next = (*end == '\n') ? end + 1 : end;
        *end = '\0';
        value += strspn(value, " \t");
        for (char *e = value + strlen(value); e > value && isspace((unsigned char)e[-1]); ) {
            *--e = '\0';
        }
        set_field(p, s, value, more);
        s = next;
    }
    if (p->name == NULL || !pkg_name_ok(p->name)) {
        return "no name, or not one a package may have";
    }
    if (p->version == NULL || !pkg_version_ok(p->version)) {
        return "no version, or not one a package may have";
    }
    return (p->arch == NULL) ? "no architecture" : NULL;
}

bool pkg_parse(pkg_list_t *l, char *text, const pkg_src_t *src, const char **why)
{
    if (l->texts == (int)(sizeof(l->text) / sizeof(l->text[0]))) {
        free(text);
        *why = "too many packages";
        return false;
    }
    l->text[l->texts++] = text;

    /* Lines end as Unix's do, and one with only blanks is empty. */
    char *to = text;
    for (const char *from = text; *from != '\0'; ) {
        const size_t n = strcspn(from, "\n"), blank = strspn(from, " \t\r");
        if (blank < n) {
            memmove(to, from, n);
            to += n;
            to -= to[-1] == '\r';
        }
        from += n;
        if (*from == '\n') {
            *to++ = '\n';
            from++;
        }
    }
    *to = '\0';

    for (char *s = text; ; ) {
        s += strspn(s, "\n");
        if (*s == '\0') {
            return true;
        }
        char *const end  = strstr(s, "\n\n");
        char *const next = (end != NULL) ? end + 2 : s + strlen(s);
        if (end != NULL) {
            end[1] = '\0';
        }
        pkg_t *const p = pkg_add(l);
        *why = (p == NULL) ? "out of memory" : parse_stanza(p, s);
        if (*why != NULL) {
            l->n -= p != NULL;
            return false;
        }
        p->src = src;
        s      = next;
    }
}

const pkg_t *pkg_find(const pkg_list_t *l, const char *name)
{
    for (int i = 0; i < l->n; i++) {
        if (strcmp(l->v[i].name, name) == 0) {
            return &l->v[i];
        }
    }
    return NULL;
}

static bool fits(const pkg_t *p, const char *arch)
{
    return strcmp(p->arch, arch) == 0 || strcmp(p->arch, "all") == 0;
}

const pkg_t *pkg_newest(const pkg_list_t *l, const char *name, const char *arch)
{
    const pkg_t *best = NULL;

    for (int i = 0; i < l->n; i++) {
        const pkg_t *const p = &l->v[i];
        if (strcmp(p->name, name) == 0 && fits(p, arch) &&
            (best == NULL || pkg_version_cmp(p->version, best->version) > 0)) {
            best = p;
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Needs                                                               */
/* ------------------------------------------------------------------ */

/* "name (>= 1.2)": what one alternative of a need says. */
typedef struct {
    char name[PKG_NAME_MAX];
    char rel[3];                /* "" when any version will do */
    char version[PKG_NAME_MAX];
} term_t;

/* The next term at *p and what follows it, ',' '|' or '\0'; false for one that cannot be read. */
static bool term_next(const char **p, term_t *t, char *after)
{
    const char *s = *p + strspn(*p, " \t");
    size_t      n = strcspn(s, " \t(,|");

    memset(t, 0, sizeof(*t));
    if (n == 0 || n >= sizeof(t->name)) {
        return false;
    }
    memcpy(t->name, s, n);
    s += n;
    s += strspn(s, " \t");
    if (*s == '(') {
        s++;
        s += strspn(s, " \t");
        n = strspn(s, "<>=");
        if (n == 0 || n > 2) {
            return false;
        }
        memcpy(t->rel, s, n);
        s += n;
        s += strspn(s, " \t");
        n = strcspn(s, " \t)");
        if (n == 0 || n >= sizeof(t->version)) {
            return false;
        }
        memcpy(t->version, s, n);
        s += n;
        s += strspn(s, " \t");
        if (*s++ != ')' || !pkg_version_ok(t->version)) {
            return false;
        }
        s += strspn(s, " \t");
    }
    *after = *s;
    *p     = (*s == '\0') ? s : s + 1;
    return *after == ',' || *after == '|' || *after == '\0';
}

static bool version_is(const char *have, const char *rel, const char *want)
{
    const int d = pkg_version_cmp(have, want);

    return strcmp(rel, ">=") == 0 ? d >= 0
         : strcmp(rel, "<=") == 0 ? d <= 0
         : strcmp(rel, ">>") == 0 ? d > 0
         : strcmp(rel, "<<") == 0 ? d < 0
         : strcmp(rel, "=") == 0 && d == 0;
}

/* Whether p is what t asks for, by its name or by what it provides. */
static bool answers(const pkg_t *p, const term_t *t)
{
    if (strcmp(p->name, t->name) == 0 && (t->rel[0] == '\0' || version_is(p->version, t->rel, t->version))) {
        return true;
    }
    term_t v;
    char   after = ',';
    for (const char *s = p->provides; s != NULL && after != '\0' && term_next(&s, &v, &after); ) {
        if (strcmp(v.name, t->name) == 0 &&
            (t->rel[0] == '\0' || (v.version[0] != '\0' && version_is(v.version, t->rel, t->version)))) {
            return true;
        }
    }
    return false;
}

typedef struct {
    const pkg_list_t *from;
    const char       *arch;
    const pkg_t     **set;      /* what will be installed when all is done */
    int               set_n, set_cap;
    const pkg_t     **order;
    int               n, max;
    char             *err;
    size_t            err_len;
} plan_t;

static const pkg_t *in_set(const plan_t *w, const term_t *t, const pkg_t *but)
{
    for (int i = 0; i < w->set_n; i++) {
        if (w->set[i] != but && answers(w->set[i], t)) {
            return w->set[i];
        }
    }
    return NULL;
}

static bool set_put(plan_t *w, const pkg_t *p)
{
    for (int i = 0; i < w->set_n; i++) {
        if (strcmp(w->set[i]->name, p->name) == 0) {
            w->set[i] = p;
            return true;
        }
    }
    if (w->set_n == w->set_cap) {
        return false;
    }
    w->set[w->set_n++] = p;
    return true;
}

static const pkg_t *look_up(const plan_t *w, const term_t *t)
{
    const pkg_t *best = NULL;

    for (int i = 0; i < w->from->n; i++) {
        const pkg_t *const p = &w->from->v[i];
        if (!fits(p, w->arch) || !answers(p, t)) {
            continue;
        }
        const bool named = strcmp(p->name, t->name) == 0;
        if (best == NULL || (named && strcmp(best->name, t->name) != 0) ||
            (strcmp(p->name, best->name) == 0 && pkg_version_cmp(p->version, best->version) > 0)) {
            best = p;
        }
    }
    return best;
}

/* p, and before it what it needs and neither is there nor planned. */
static bool plan_one(plan_t *w, const pkg_t *p, int depth)
{
    for (int i = 0; i < w->n; i++) {
        if (w->order[i] == p) {
            return true;
        }
    }
    if (depth > PLAN_MAX || !set_put(w, p)) {
        snprintf(w->err, w->err_len, "%s needs too many others", p->name);
        return false;
    }

    term_t t;
    char   after = ',';
    for (const char *s = p->depends; s != NULL && *s != '\0' && after != '\0'; ) {
        const pkg_t *found = NULL;
        bool         there = false;
        const char  *const group = s;
        do {
            if (!term_next(&s, &t, &after)) {
                snprintf(w->err, w->err_len, "%s has a need that cannot be read: %.60s", p->name, group);
                return false;
            }
            there = there || in_set(w, &t, NULL) != NULL;
            found = (there || found != NULL) ? found : look_up(w, &t);
        } while (after == '|');
        if (!there && found != NULL && !plan_one(w, found, depth + 1)) {
            return false;
        }
    }
    if (w->n == w->max) {
        snprintf(w->err, w->err_len, "more than %d packages at once", w->max);
        return false;
    }
    w->order[w->n++] = p;
    return true;
}

/* Every need of every package in the set is met, and nothing in it excludes another. */
static bool set_sound(const plan_t *w)
{
    for (int i = 0; i < w->set_n; i++) {
        const pkg_t *const p = w->set[i];
        term_t t;
        char   after = ',';

        for (const char *s = p->depends; s != NULL && *s != '\0' && after != '\0'; ) {
            bool met = false;
            const char *const group = s + strspn(s, " \t");
            do {
                if (!term_next(&s, &t, &after)) {
                    snprintf(w->err, w->err_len, "%s has a need that cannot be read: %.60s", p->name, group);
                    return false;
                }
                met = met || in_set(w, &t, NULL) != NULL;
            } while (after == '|');
            if (!met) {
                snprintf(w->err, w->err_len, "%s needs %.*s, which is not to be had", p->name,
                         (int)strcspn(group, ","), group);
                return false;
            }
        }
        after = ',';
        for (const char *s = p->conflicts; s != NULL && *s != '\0' && after != '\0'; ) {
            if (!term_next(&s, &t, &after)) {
                break;
            }
            const pkg_t *const other = in_set(w, &t, p);
            if (other != NULL) {
                snprintf(w->err, w->err_len, "%s and %s cannot be installed together", p->name, other->name);
                return false;
            }
        }
    }
    return true;
}

static bool plan_begin(plan_t *w, const pkg_list_t *have, int more, char *err, size_t err_len)
{
    w->err     = err;
    w->err_len = err_len;
    w->set_cap = have->n + more;
    w->set     = espix_any_malloc((size_t)w->set_cap * sizeof(*w->set) + 1);
    if (w->set == NULL) {
        snprintf(err, err_len, "out of memory");
        return false;
    }
    for (int i = 0; i < have->n; i++) {
        w->set[w->set_n++] = &have->v[i];
    }
    return true;
}

int pkg_plan(const pkg_list_t *have, const pkg_list_t *from, const char *arch, const pkg_t *const *want, int n,
             const pkg_t **order, int max, char *err, size_t err_len)
{
    plan_t w = { .from = from, .arch = arch, .order = order, .max = max };

    if (!plan_begin(&w, have, n + max, err, err_len)) {
        return -1;
    }
    bool ok = true;
    for (int i = 0; ok && i < n; i++) {
        ok = fits(want[i], arch);
        if (!ok) {
            snprintf(err, err_len, "%s is for %s, and this board is %s", want[i]->name, want[i]->arch, arch);
        }
        ok = ok && plan_one(&w, want[i], 0);
    }
    ok = ok && set_sound(&w);
    free(w.set);
    return ok ? w.n : -1;
}

bool pkg_can_go(const pkg_list_t *have, char *const *names, int n, char *err, size_t err_len)
{
    plan_t w = { 0 };

    if (!plan_begin(&w, have, 0, err, err_len)) {
        return false;
    }
    int kept = 0;
    for (int i = 0; i < w.set_n; i++) {
        bool goes = false;
        for (int k = 0; k < n; k++) {
            goes = goes || strcmp(names[k], w.set[i]->name) == 0;
        }
        if (!goes) {
            w.set[kept++] = w.set[i];
        }
    }
    w.set_n = kept;
    const bool ok = set_sound(&w);
    free(w.set);
    return ok;
}
