/*
 * Files: the desktop's window on the filesystem. Places down the left, the directory as a
 * list -- directories first, by name without regard to case -- and opening a file in
 * whatever app the registry says handles it. Reads only, and never mounts anything.
 *
 * The list is what readdir says, at once; the sizes follow from a task of their own, because
 * a stat on the rootfs works out the file's mode and can take tens of milliseconds.
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"

#include "espix_fonts.h"
#include "espix_icons.h"
#include "espix_kernel.h"
#include "espix_places.h"
#include "espix_task.h"

#include "desk.h"

#define TAG "files"

#define ENTRIES_MAX 256
#define NAME_MAX_   64
#define PLACES_W    150
#define ROW_H       28

#define SIZER_STACK 6144
#define SIZER_BATCH 8

typedef struct {
    char      name[NAME_MAX_];
    bool      is_dir;
    bool      truncated;        /* the name did not fit: it cannot be opened */
    uint32_t  size;
    lv_obj_t *size_label;       /* where the size goes when it is known; NULL for a directory */
} entry_t;

/* One listing's sizes, worked out off the desktop's task. */
typedef struct {
    uint32_t gen;
    char     dir[ESPIX_PATH_MAX];
    int      n;
    struct {
        char name[NAME_MAX_];
        bool skip;
    } ents[ENTRIES_MAX];
} sizer_job_t;

typedef struct {
    uint32_t gen;
    int      n;
    int      idx[SIZER_BATCH];
    uint32_t size[SIZER_BATCH];
} sizer_out_t;

static desk_win_t   *s_win;
static lv_obj_t     *s_places_box, *s_path, *s_list, *s_status;
static espix_place_t s_places[ESPIX_PLACES_MAX];
static int           s_nplaces;
static char          s_cwd[ESPIX_PATH_MAX];
static entry_t      *s_ents;
static int           s_nents;
static int           s_sel;     /* row 0 is "..", the listing follows */
static volatile uint32_t s_gen; /* which listing a size is for; changes on every go() */

static void go(const char *path);

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

static void path_parent(const char *in, char *out, size_t n)
{
    strlcpy(out, in, n);
    char *slash = strrchr(out, '/');

    if (slash == NULL || in[0] != '/' || in[1] == '\0') {
        strlcpy(out, "/", n);
    } else if (slash == out) {
        out[1] = '\0';
    } else {
        *slash = '\0';
    }
}

static void path_child(const char *base, const char *name, char *out, size_t n)
{
    strlcpy(out, base, n);
    if (strcmp(base, "/") != 0) {
        strlcat(out, "/", n);
    }
    strlcat(out, name, n);
}

static const char *home(void)
{
    struct stat st;

    return (stat("/home/esp", &st) == 0 && S_ISDIR(st.st_mode)) ? "/home/esp" : "/";
}

static void size_text(uint32_t n, char *out, size_t len)
{
    if (n < 1024u) {
        snprintf(out, len, "%u B", (unsigned)n);
    } else if (n < 1024u * 1024u) {
        snprintf(out, len, "%u K", (unsigned)(n / 1024u));
    } else {
        snprintf(out, len, "%u.%u M", (unsigned)(n / (1024u * 1024u)),
                 (unsigned)(((n % (1024u * 1024u)) * 10u) / (1024u * 1024u)));
    }
}

/* ------------------------------------------------------------------ */
/* The listing                                                         */
/* ------------------------------------------------------------------ */

static int ent_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;

    if (x->is_dir != y->is_dir) {
        return x->is_dir ? -1 : 1;
    }
    return strcasecmp(x->name, y->name);
}

/* errno is cleared before each readdir: NULL means both the end and a failure. */
static void scan(char *status, size_t len)
{
    s_nents   = 0;
    status[0] = '\0';

    DIR *d = opendir(s_cwd);
    if (d == NULL) {
        snprintf(status, len, "%.120s: %.40s", s_cwd, strerror(errno));
        return;
    }
    int read_errno = 0;
    for (;;) {
        errno = 0;
        const struct dirent *e = readdir(d);
        if (e == NULL) {
            read_errno = errno;
            break;
        }
        if (e->d_name[0] == '\0') {
            continue;
        }
        if (s_nents >= ENTRIES_MAX) {
            snprintf(status, len, "showing the first %d entries", ENTRIES_MAX);
            break;
        }
        entry_t *ent = &s_ents[s_nents++];
        memset(ent, 0, sizeof(*ent));
        ent->truncated = strlcpy(ent->name, e->d_name, sizeof(ent->name)) >= sizeof(ent->name);
        ent->is_dir    = (e->d_type == DT_DIR);

        /* Only where readdir cannot say which it is: a directory is listed first. */
        char        child[ESPIX_PATH_MAX];
        struct stat st;
        if (e->d_type == DT_UNKNOWN && strlen(s_cwd) + 1 + strlen(e->d_name) < sizeof(child)) {
            path_child(s_cwd, e->d_name, child, sizeof(child));
            if (stat(child, &st) == 0) {
                ent->is_dir = S_ISDIR(st.st_mode);
            }
        }
    }
    closedir(d);
    if (read_errno != 0) {
        snprintf(status, len, "listing stopped: %.100s", strerror(read_errno));
    }
    qsort(s_ents, (size_t)s_nents, sizeof(*s_ents), ent_cmp);
}

/* ------------------------------------------------------------------ */
/* Rows                                                                */
/* ------------------------------------------------------------------ */

static void activate(int row);

/* Going somewhere rebuilds the rows, so a row's own event only asks for it. */
static char s_go_to[ESPIX_PATH_MAX];
static int  s_open_row = -1;

static void deferred(void *arg)
{
    (void)arg;
    if (s_win == NULL) {
        return;
    }
    if (s_open_row >= 0) {
        const int row = s_open_row;
        s_open_row = -1;
        activate(row);
    } else if (s_go_to[0] != '\0') {
        char path[ESPIX_PATH_MAX];
        strlcpy(path, s_go_to, sizeof(path));
        s_go_to[0] = '\0';
        go(path);
    }
}

static void place_clicked(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);

    if (i >= 0 && i < s_nplaces) {
        strlcpy(s_go_to, s_places[i].path, sizeof(s_go_to));
        lv_async_call(deferred, NULL);
    }
}

static const char *icon_for(const entry_t *e)
{
    if (e == NULL || e->is_dir) {
        return ESPIX_ICON_FOLDER;
    }
    const char *dot = strrchr(e->name, '.');
    if (dot != NULL) {
        if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) {
            return ESPIX_ICON_IMAGE;
        }
        if (!strcasecmp(dot, ".mp3") || !strcasecmp(dot, ".wav") || !strcasecmp(dot, ".aac")
            || !strcasecmp(dot, ".flac")) {
            return ESPIX_ICON_MUSIC;
        }
        if (!strcasecmp(dot, ".avi") || !strcasecmp(dot, ".mjpg") || !strcasecmp(dot, ".mjpeg")) {
            return ESPIX_ICON_FILM;
        }
    }
    return ESPIX_ICON_FILE_TEXT;
}

static void select_row(int row, bool scroll)
{
    const int n = (int)lv_obj_get_child_count(s_list);

    if (n == 0) {
        return;
    }
    row = LV_CLAMP(0, row, n - 1);
    lv_obj_t *was = lv_obj_get_child(s_list, s_sel);
    if (was != NULL) {
        lv_obj_remove_state(was, LV_STATE_CHECKED);
    }
    s_sel = row;
    lv_obj_t *now = lv_obj_get_child(s_list, row);
    lv_obj_add_state(now, LV_STATE_CHECKED);
    if (scroll) {
        lv_obj_scroll_to_view(now, LV_ANIM_OFF);
    }
}

static void activate(int row)
{
    char path[ESPIX_PATH_MAX];

    if (row == 0) {
        path_parent(s_cwd, path, sizeof(path));
        go(path);
        return;
    }
    const entry_t *e = (row - 1 < s_nents) ? &s_ents[row - 1] : NULL;
    if (e == NULL) {
        return;
    }
    if (e->truncated) {
        lv_label_set_text_fmt(s_status, "%s: name too long to open", e->name);
        return;
    }
    path_child(s_cwd, e->name, path, sizeof(path));
    if (e->is_dir) {
        go(path);
    } else if (!apps_open_file(path)) {
        lv_label_set_text_fmt(s_status, "%s: nothing opens it", e->name);
    }
}

static void row_event(lv_event_t *e)
{
    const int row = (int)lv_obj_get_index(lv_event_get_current_target_obj(e));

    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        select_row(row, false);
    } else {
        s_open_row = row;
        lv_async_call(deferred, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Sizes                                                               */
/* ------------------------------------------------------------------ */

static void sizes_arrived(void *arg)
{
    sizer_out_t *o = arg;

    if (s_win != NULL && o->gen == s_gen) {
        for (int i = 0; i < o->n; i++) {
            entry_t *e = &s_ents[o->idx[i]];
            char     text[16];

            e->size = o->size[i];
            size_text(e->size, text, sizeof(text));
            if (e->size_label != NULL) {
                lv_label_set_text(e->size_label, text);
            }
        }
    }
    free(o);
}

/* A full queue is a busy desktop: wait for it a little rather than lose the sizes. */
static void sizer_send(sizer_out_t **o)
{
    if (*o == NULL || (*o)->n == 0) {
        return;
    }
    for (int tries = 0; tries < 20 && (*o)->gen == s_gen; tries++) {
        if (espix_desktop_post(sizes_arrived, *o)) {
            *o = NULL;
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    (*o)->n = 0;
}

static void sizer_task(void *arg)
{
    sizer_job_t *job = arg;
    sizer_out_t *o   = NULL;

    for (int i = 0; i < job->n && job->gen == s_gen; i++) {
        char        child[ESPIX_PATH_MAX];
        struct stat st;

        if (job->ents[i].skip) {
            continue;
        }
        path_child(job->dir, job->ents[i].name, child, sizeof(child));
        if (stat(child, &st) != 0) {
            continue;
        }
        if (o == NULL && (o = calloc(1, sizeof(*o))) == NULL) {
            break;
        }
        o->gen          = job->gen;
        o->idx[o->n]    = i;
        o->size[o->n++] = (uint32_t)st.st_size;
        if (o->n == SIZER_BATCH || i + 1 == job->n) {
            sizer_send(&o);
        }
    }
    sizer_send(&o);
    free(o);
    heap_caps_free(job);
}

/* The sizes of what go() listed, from a task: the rows show at once and fill in. */
static void sizer_start(void)
{
    sizer_job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (job == NULL) {
        return;
    }
    job->gen = s_gen;
    job->n   = s_nents;
    strlcpy(job->dir, s_cwd, sizeof(job->dir));
    for (int i = 0; i < s_nents; i++) {
        strlcpy(job->ents[i].name, s_ents[i].name, sizeof(job->ents[i].name));
        job->ents[i].skip = s_ents[i].is_dir || s_ents[i].truncated;
    }
    TaskHandle_t task = NULL;
    if (espix_kthread_start(&(const espix_kthread_t){
            .name = "espix:files", .fn = sizer_task, .arg = job, .stack = SIZER_STACK,
            .priority = 3, .core = tskNO_AFFINITY }, &task) != ESP_OK || task == NULL) {
        heap_caps_free(job);
    }
}

static lv_obj_t *row_add(const char *icon, const char *name, const char *size)
{
    lv_obj_t *r = lv_obj_create(s_list);

    lv_obj_remove_style_all(r);
    theme_item(r);
    lv_obj_set_size(r, LV_PCT(100), ROW_H);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, 8, 0);
    lv_obj_set_clickable(r, true);
    lv_obj_set_scrollable(r, false);
    lv_obj_add_event_cb(r, row_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(r, row_event, LV_EVENT_DOUBLE_CLICKED, NULL);

    lv_obj_t *i = theme_icon(r, icon, 16);
    lv_obj_set_style_text_color(i, desk_pal.text_dim, 0);
    lv_obj_t *l = lv_label_create(r);
    lv_label_set_text(l, name);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(l, 1);
    if (size == NULL) {
        return NULL;
    }
    lv_obj_t *s = lv_label_create(r);
    lv_label_set_text(s, size);
    lv_obj_set_style_text_color(s, desk_pal.text_dim, 0);
    return s;
}

/* The heading: the path, cut from the left when it does not fit, so the end is what shows. */
static void heading_set(void)
{
    const lv_font_t *f = lv_obj_get_style_text_font(s_path, 0);
    const int32_t    w = lv_obj_get_content_width(s_path);
    const char      *p = s_cwd;
    char             buf[ESPIX_PATH_MAX + 4];

    lv_point_t sz;

    for (;;) {
        lv_text_get_size(&sz, p, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (*p == '\0' || sz.x <= w - 16) {
            break;
        }
        p++;
    }
    snprintf(buf, sizeof(buf), "%s%s", p == s_cwd ? "" : "\xE2\x80\xA6", p);
    lv_label_set_text(s_path, buf);
}

static void places_build(void)
{
    lv_obj_clean(s_places_box);
    s_nplaces = (int)espix_places(s_places, ESPIX_PLACES_MAX);
    for (int i = 0; i < s_nplaces; i++) {
        lv_obj_t *r = lv_obj_create(s_places_box);

        lv_obj_remove_style_all(r);
        theme_item(r);
        lv_obj_set_size(r, LV_PCT(100), ROW_H);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(r, 8, 0);
        lv_obj_set_clickable(r, true);

        const char *p = s_places[i].path;
        const size_t n = strlen(p);
        const bool   here = strcmp(s_cwd, p) == 0
                           || (strcmp(p, "/") != 0 && strncmp(s_cwd, p, n) == 0 && s_cwd[n] == '/');
        if (here) {
            lv_obj_add_state(r, LV_STATE_CHECKED);
        }
        theme_icon(r, s_places[i].volume ? ESPIX_ICON_HARD_DRIVE
                      : strcmp(p, "/") == 0 ? ESPIX_ICON_MONITOR : ESPIX_ICON_FOLDER, 16);
        lv_obj_t *l = lv_label_create(r);
        lv_label_set_text(l, s_places[i].label);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_flex_grow(l, 1);
        lv_obj_add_event_cb(r, place_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static void go(const char *path)
{
    char status[160];

    if (path == NULL || path[0] != '/') {
        return;
    }
    strlcpy(s_cwd, path, sizeof(s_cwd));
    s_gen++;
    scan(status, sizeof(status));

    lv_obj_clean(s_list);
    row_add(ESPIX_ICON_ARROW_UP, "..", NULL);
    for (int i = 0; i < s_nents; i++) {
        s_ents[i].size_label = row_add(icon_for(&s_ents[i]), s_ents[i].name, s_ents[i].is_dir ? NULL : "");
    }
    sizer_start();
    s_sel = 0;
    select_row(0, true);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);

    lv_obj_update_layout(s_path);
    heading_set();
    places_build();
    if (status[0] != '\0') {
        lv_label_set_text(s_status, status);
    } else {
        lv_label_set_text_fmt(s_status, "%d item%s", s_nents, s_nents == 1 ? "" : "s");
    }
    desk_win_set_title(s_win, s_cwd);
}

/* ------------------------------------------------------------------ */
/* The window                                                          */
/* ------------------------------------------------------------------ */

static bool files_key(desk_win_t *w, uint32_t ks, bool down, void *ctx)
{
    (void)w;
    (void)ctx;
    const int page = LV_MAX(1, lv_obj_get_height(s_list) / ROW_H - 1);
    char      up[ESPIX_PATH_MAX];

    if (!down) {
        return true;
    }
    switch (ks) {
    case 0xFF52: select_row(s_sel - 1, true); break;            /* Up */
    case 0xFF54: select_row(s_sel + 1, true); break;            /* Down */
    case 0xFF55: select_row(s_sel - page, true); break;         /* Page Up */
    case 0xFF56: select_row(s_sel + page, true); break;         /* Page Down */
    case 0xFF50: select_row(0, true); break;                    /* Home */
    case 0xFF57: select_row(s_nents, true); break;              /* End */
    case 0xFF0D:
    case 0xFF8D: activate(s_sel); break;                        /* Return */
    case 0xFF08:                                                /* BackSpace */
        path_parent(s_cwd, up, sizeof(up));
        go(up);
        break;
    case 0xFFC2: go(s_cwd); break;                              /* F5 */
    default: return false;
    }
    return true;
}

static void files_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    lv_async_call_cancel(deferred, NULL);
    s_gen++;
    heap_caps_free(s_ents);
    s_ents = NULL;
    s_win  = NULL;
}

static void files_resized(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    lv_obj_update_layout(desk_win_content(s_win));
    heading_set();
}

static const desk_win_ops_t s_ops = { .key = files_key, .close = files_close, .resized = files_resized };

void files_open(const char *path)
{
    if (s_win != NULL) {
        if (path != NULL) {
            go(path);
        }
        desk_win_present(s_win);
        return;
    }
    s_ents = heap_caps_calloc(ENTRIES_MAX, sizeof(entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ents == NULL) {
        return;
    }
    s_win = desk_win_new("Files", 640, 440, &s_ops, NULL);
    if (s_win == NULL) {
        heap_caps_free(s_ents);
        s_ents = NULL;
        return;
    }
    lv_obj_t *c = desk_win_content(s_win);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);

    s_places_box = lv_obj_create(c);
    lv_obj_remove_style_all(s_places_box);
    lv_obj_set_size(s_places_box, PLACES_W, LV_PCT(100));
    lv_obj_set_style_bg_opa(s_places_box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_places_box, lv_color_hex(0x17191E), 0);
    lv_obj_set_style_pad_all(s_places_box, 6, 0);
    lv_obj_set_style_pad_row(s_places_box, 2, 0);
    lv_obj_set_flex_flow(s_places_box, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *pane = lv_obj_create(c);
    lv_obj_remove_style_all(pane);
    lv_obj_set_height(pane, LV_PCT(100));
    lv_obj_set_flex_grow(pane, 1);
    lv_obj_set_style_pad_all(pane, 8, 0);
    lv_obj_set_style_pad_row(pane, 6, 0);
    lv_obj_set_flex_flow(pane, LV_FLEX_FLOW_COLUMN);

    s_path = lv_label_create(pane);
    lv_obj_set_width(s_path, LV_PCT(100));
    lv_obj_set_style_text_font(s_path, &espix_font_ui_bold_16, 0);
    lv_label_set_long_mode(s_path, LV_LABEL_LONG_MODE_CLIP);

    s_list = lv_obj_create(pane);
    lv_obj_remove_style_all(s_list);
    lv_obj_add_style(s_list, theme_style_scrollbar(), LV_PART_SCROLLBAR);
    lv_obj_set_width(s_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_list, 1);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_right(s_list, 12, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    s_status = lv_label_create(pane);
    lv_obj_set_style_text_color(s_status, desk_pal.text_dim, 0);
    lv_obj_set_style_text_font(s_status, &espix_font_ui_12, 0);

    go(path != NULL ? path : home());
}
