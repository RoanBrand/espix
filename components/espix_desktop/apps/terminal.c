/*
 * The terminal: a shell session in a window, emulated by libvterm and drawn by LVGL.
 *
 * espix_term runs the session (its tty, line editor and shell) and hands every byte of
 * output here raw. libvterm turns the bytes into cells -- xterm's scroll regions, alternate
 * screen, 256 and 24-bit colour, UTF-8 -- and says which cells changed; only those are
 * invalidated and redrawn. Keys go through libvterm too, so they are encoded the way the
 * running program asked (keypad mode, modifiers).
 *
 * libvterm and LVGL belong to the desktop's task. Output from the shell's task waits in a
 * ring buffer for that task, and a writer finding it full waits: the screen paces the
 * program, as a real terminal does.
 */

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "vterm.h"

#include "espix_fonts.h"
#include "espix_kernel.h"
#include "espix_shell.h"
#include "espix_task.h"
#include "espix_term.h"
#include "espix_vt.h"

#include "desk.h"

#define TAG "terminal"

#define COLS      80
#define ROWS      24
#define CW        ESPIX_TERM_CELL_W
#define CH        ESPIX_TERM_CELL_H
#define PAD_X     6
#define PAD_Y     4
#define SB_W      6             /* the scrollbar, inside the right padding */
#define TERM_MAX  3             /* espix_term's editor slots, less the console's */
#define RING      (16 * 1024)
#define DRAIN_MAX (8 * 1024)    /* per turn, so a flood cannot starve the rest of the desktop */
#define DRAIN_US  (14 * 1000)   /* output in bulk is taken a frame at a time */
#define ENDED_WAIT_MS 2000
#define LINE_MAX_COLS ESPIX_TERM_MAX_COLS

/* A scrollback cell: what is drawn, in eight bytes. */
typedef struct {
    uint16_t ch;
    uint16_t fg, bg;            /* RGB565 */
    uint8_t  attr;              /* ESPIX_VT_* */
    uint8_t  width;
} sb_cell_t;

typedef struct term_win {
    desk_win_t   *win;
    lv_obj_t     *view;
    espix_term_t *term;
    espix_vt_t    v;            /* libvterm, its colours and the modifier keys */
    int           cols, rows;
    bool          closing;
    bool          focused;

    VTermPos cursor;
    bool     cursor_on;
    int      cursor_shape;

    /* Output from the shell's task, waiting for this one. */
    uint8_t          *ring;
    size_t            head, tail;   /* tail: next to read */
    SemaphoreHandle_t ring_lock;
    SemaphoreHandle_t ring_space;
    bool              drain_posted;
    lv_timer_t       *drain_timer;
    int64_t           drained_at;

    /* Lines scrolled off the top, oldest first; `back` lines up from live when scrolled back. */
    sb_cell_t *sb;
    int        sb_max, sb_n, sb_first, sb_cols;
    int        back;
    bool       sb_grab;
    bool       sb_keep;         /* a resize may not pull lines back: the screen is not full */

    /* Invalidated since LVGL last drew: the surface does not match libvterm's screen. */
    bool   stale;
    VTermPos drawn_cur;         /* where the cursor block was last drawn, or row -1 */

    /* libvterm is never re-entered, and its replies reach the tty only once it has returned. */
    int    busy;
    bool   in_input;
    char   out[256];
    size_t out_len;

    char title[ESPIX_WINDOW_TITLE_MAX];
    int  title_len;

    struct term_win *next;
} term_win_t;

static term_win_t *s_terms;

static int term_count(void)
{
    int n = 0;

    for (term_win_t *t = s_terms; t != NULL; t = t->next) {
        n += !t->closing;
    }
    return n;
}

static void unlink_term(term_win_t *tw)
{
    for (term_win_t **p = &s_terms; *p != NULL; p = &(*p)->next) {
        if (*p == tw) {
            *p = tw->next;
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Geometry                                                            */
/* ------------------------------------------------------------------ */

static lv_area_t view_box(term_win_t *tw)
{
    lv_area_t a;

    lv_obj_get_coords(tw->view, &a);
    return a;
}

/* Where a screen row's top is on the display, given how far back the view is scrolled. */
static int32_t row_y(term_win_t *tw, int row)
{
    return view_box(tw).y1 + PAD_Y + (row + tw->back) * CH;
}

static void invalidate_cells(term_win_t *tw, int r0, int r1, int c0, int c1)
{
    if (tw->view == NULL) {
        return;
    }
    const lv_area_t b = view_box(tw);
    lv_area_t       a = {
        .x1 = b.x1 + PAD_X + c0 * CW,
        .y1 = row_y(tw, r0),
        .x2 = b.x1 + PAD_X + c1 * CW - 1,
        .y2 = row_y(tw, r1) - 1,
    };
    if (c0 == 0) {
        a.x1 = b.x1;
    }
    if (c1 >= tw->cols) {
        a.x2 = b.x2;
    }
    lv_obj_invalidate_area(tw->view, &a);
}

/* ------------------------------------------------------------------ */
/* libvterm's side                                                     */
/* ------------------------------------------------------------------ */

static int on_damage(VTermRect r, void *user)
{
    term_win_t *tw = user;

    invalidate_cells(tw, r.start_row, r.end_row, r.start_col, r.end_col);
    tw->stale = true;           /* content changed: the pixels may not slide past it */
    return 1;
}

/*
 * A scroll: whole rows moved up or down. Where the surface is up to date the pixels slide and
 * a viewer copies them; only the rows uncovered are drawn. Otherwise libvterm damages them.
 */
static int on_moverect(VTermRect dest, VTermRect src, void *user)
{
    term_win_t *tw = user;

    if (tw->stale || tw->back != 0 || tw->win == NULL || src.start_col != 0 || src.end_col < tw->cols
        || dest.start_col != src.start_col || dest.end_col != src.end_col
        || dest.end_row - dest.start_row != src.end_row - src.start_row) {
        return 0;
    }
    const lv_area_t b  = view_box(tw);
    const int       dy = (dest.start_row - src.start_row) * CH;

    desk_win_scroll(tw->win, (espix_rect_t){ b.x1 + PAD_X, row_y(tw, dest.start_row), tw->cols * CW,
                                             (dest.end_row - dest.start_row) * CH }, dy);

    /* The cursor block and the scrollbar were drawn into those pixels and went with them. */
    const int moved = tw->drawn_cur.row + dest.start_row - src.start_row;
    if (tw->drawn_cur.row >= 0 && moved >= dest.start_row && moved < dest.end_row) {
        invalidate_cells(tw, moved, moved + 1, tw->drawn_cur.col, tw->drawn_cur.col + 2);
    }
    tw->drawn_cur.row = -1;
    if (tw->sb_n > 0) {
        const lv_area_t bar = { b.x2 - SB_W, b.y1, b.x2, b.y2 };
        lv_obj_invalidate_area(tw->view, &bar);
    }
    return 1;
}

static int on_movecursor(VTermPos pos, VTermPos old, int visible, void *user)
{
    term_win_t *tw = user;

    invalidate_cells(tw, old.row, old.row + 1, old.col, old.col + 2);
    tw->cursor    = pos;
    tw->cursor_on = visible;
    invalidate_cells(tw, pos.row, pos.row + 1, pos.col, pos.col + 2);
    return 1;
}

static int on_settermprop(VTermProp prop, VTermValue *v, void *user)
{
    term_win_t *tw = user;

    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE:
        tw->cursor_on = v->boolean;
        invalidate_cells(tw, tw->cursor.row, tw->cursor.row + 1, tw->cursor.col, tw->cursor.col + 1);
        return 1;
    case VTERM_PROP_CURSORSHAPE:
        tw->cursor_shape = v->number;
        return 1;
    case VTERM_PROP_TITLE:
        if (v->string.initial) {
            tw->title_len = 0;
        }
        for (size_t i = 0; i < v->string.len && tw->title_len < (int)sizeof(tw->title) - 1; i++) {
            tw->title[tw->title_len++] = v->string.str[i];
        }
        tw->title[tw->title_len] = '\0';
        if (v->string.final && tw->win != NULL) {
            desk_win_set_title(tw->win, tw->title_len > 0 ? tw->title : "Terminal");
        }
        return 1;
    default:
        return 0;
    }
}

static int on_sb_pushline(int cols, const VTermScreenCell *cells, void *user)
{
    term_win_t *tw = user;

    if (tw->sb == NULL) {
        return 0;
    }
    int slot;
    if (tw->sb_n < tw->sb_max) {
        slot = (tw->sb_first + tw->sb_n) % tw->sb_max;
        tw->sb_n++;
        if (tw->back > 0) {
            tw->back++;         /* a view scrolled back stays on the same lines */
        }
    } else {
        slot         = tw->sb_first;
        tw->sb_first = (tw->sb_first + 1) % tw->sb_max;
    }
    sb_cell_t *line = tw->sb + (size_t)slot * tw->sb_cols;

    for (int c = 0; c < tw->sb_cols; c++) {
        if (c >= cols) {
            line[c] = (sb_cell_t){ .ch = ' ', .attr = ESPIX_VT_DEFAULT_BG, .width = 1 };
            continue;
        }
        const VTermScreenCell *s = &cells[c];
        VTermColor fg = s->fg, bg = s->bg;
        if (s->attrs.reverse) {
            const VTermColor t = fg;
            fg = bg;
            bg = t;
        }
        line[c] = (sb_cell_t){
            .ch    = (s->chars[0] < 0x10000) ? (uint16_t)s->chars[0] : 0xFFFD,
            .fg    = espix_vt_rgb565(&tw->v, fg),
            .bg    = espix_vt_rgb565(&tw->v, bg),
            .attr  = (uint8_t)((s->attrs.bold ? ESPIX_VT_BOLD : 0) | (s->attrs.underline ? ESPIX_VT_UNDERLINE : 0)
                               | (!s->attrs.reverse && VTERM_COLOR_IS_DEFAULT_BG(&s->bg) ? ESPIX_VT_DEFAULT_BG : 0)),
            .width = (uint8_t)s->width,
        };
    }
    return 1;
}

static int on_sb_popline(int cols, VTermScreenCell *cells, void *user)
{
    term_win_t *tw = user;

    if (tw->sb == NULL || tw->sb_n == 0 || tw->sb_keep) {
        return 0;
    }
    tw->sb_n--;
    if (tw->back > tw->sb_n) {
        tw->back = tw->sb_n;
    }
    const sb_cell_t *line = tw->sb + (size_t)((tw->sb_first + tw->sb_n) % tw->sb_max) * tw->sb_cols;

    for (int c = 0; c < cols; c++) {
        VTermScreenCell *d = &cells[c];
        memset(d, 0, sizeof(*d));
        d->chars[0] = (c < tw->sb_cols && line[c].ch != 0) ? line[c].ch : ' ';
        d->width    = 1;
        vterm_state_get_default_colors(vterm_obtain_state(tw->v.vt), &d->fg, &d->bg);
        if (c < tw->sb_cols) {
            vterm_color_rgb(&d->fg, (uint8_t)((line[c].fg >> 8) & 0xF8), (uint8_t)((line[c].fg >> 3) & 0xFC),
                            (uint8_t)(line[c].fg << 3));
            if (!(line[c].attr & ESPIX_VT_DEFAULT_BG)) {
                vterm_color_rgb(&d->bg, (uint8_t)((line[c].bg >> 8) & 0xF8),
                                (uint8_t)((line[c].bg >> 3) & 0xFC), (uint8_t)(line[c].bg << 3));
            }
            d->attrs.bold = (line[c].attr & ESPIX_VT_BOLD) != 0;
        }
    }
    return 1;
}

static int on_sb_clear(void *user)
{
    term_win_t *tw = user;

    tw->sb_n     = 0;
    tw->sb_first = 0;
    tw->back     = 0;
    lv_obj_invalidate(tw->view);
    tw->stale = true;
    return 1;
}

static const VTermScreenCallbacks s_screen_cbs = {
    .damage      = on_damage,
    .moverect    = on_moverect,
    .movecursor  = on_movecursor,
    .settermprop = on_settermprop,
    .sb_pushline = on_sb_pushline,
    .sb_popline  = on_sb_popline,
    .sb_clear    = on_sb_clear,
};

/* libvterm's answers to queries, and the keys it encoded: typed input to the session. */
static void on_output(const char *s, size_t len, void *user)
{
    term_win_t *tw = user;

    if (tw->out_len + len <= sizeof(tw->out)) {
        memcpy(tw->out + tw->out_len, s, len);
        tw->out_len += len;
    }
}

/* What libvterm said, to the session as typed input: outside libvterm, and outside the tty's echo. */
static void flush_out(term_win_t *tw)
{
    if (tw->busy > 0 || tw->in_input) {
        return;
    }
    while (tw->out_len > 0) {
        char         buf[sizeof(tw->out)];
        const size_t n = tw->out_len;

        memcpy(buf, tw->out, n);
        tw->out_len = 0;
        if (tw->term == NULL || tw->closing) {
            continue;
        }
        tw->in_input = true;
        espix_term_input(tw->term, buf, n);
        tw->in_input = false;
    }
}

/* ------------------------------------------------------------------ */
/* Output from the session                                             */
/* ------------------------------------------------------------------ */

static size_t ring_used(const term_win_t *tw)
{
    return (tw->head + RING - tw->tail) % RING;
}

static void drain(term_win_t *tw);

/* Output after quiet goes at once; more inside a frame waits for the frame, coalesced. */
static void drain_call(void *arg)
{
    term_win_t *tw = arg;

    xSemaphoreTake(tw->ring_lock, portMAX_DELAY);
    tw->drain_posted = false;
    xSemaphoreGive(tw->ring_lock);
    if (tw->drain_timer == NULL) {
        return;
    }
    if (esp_timer_get_time() - tw->drained_at < DRAIN_US) {
        lv_timer_resume(tw->drain_timer);
        return;
    }
    tw->drained_at = esp_timer_get_time();
    drain(tw);
    desk_yield();               /* a screenful shows as it comes, not after the flood */
}

static void drain_tick(lv_timer_t *t)
{
    term_win_t *tw = lv_timer_get_user_data(t);

    xSemaphoreTake(tw->ring_lock, portMAX_DELAY);
    const bool empty = ring_used(tw) == 0;
    xSemaphoreGive(tw->ring_lock);
    if (empty) {
        lv_timer_pause(t);
        return;
    }
    tw->drained_at = esp_timer_get_time();
    drain(tw);
}

static struct { int64_t since, feed_us, draw_us, refr_us; uint32_t bytes, draws; } s_tstat;

static void tstat_log(void)
{
    const int64_t now = esp_timer_get_time();
    if (now - s_tstat.since >= 2000000) {
        if (s_tstat.bytes > 0) {
            espix_klog(ESPIX_KLOG_DEBUG, TAG, "%u bytes: parse %lld ms, %u draws %lld ms, catch-up %lld ms",
                       (unsigned)s_tstat.bytes, (long long)(s_tstat.feed_us / 1000), (unsigned)s_tstat.draws,
                       (long long)(s_tstat.draw_us / 1000), (long long)(s_tstat.refr_us / 1000));
        }
        s_tstat = (typeof(s_tstat)){ .since = now };
    }
}

static void feed(term_win_t *tw, const char *data, size_t len)
{
    if (tw->v.vt != NULL && len > 0) {
        const int64_t t0 = esp_timer_get_time();
        tw->busy++;
        vterm_input_write(tw->v.vt, data, len);
        tw->busy--;
        s_tstat.feed_us += esp_timer_get_time() - t0;
        s_tstat.bytes   += (uint32_t)len;
        tstat_log();
    }
}

/* What waits in the ring, into libvterm; on the desktop's task. */
/* Draw what is waiting, so the surface is libvterm's screen before it moves anything. */
static void catch_up(term_win_t *tw)
{
    if (tw->stale && tw->win != NULL) {
        const int64_t t0 = esp_timer_get_time();
        tw->stale = false;
        lv_refr_now(desk_win_display(tw->win));
        s_tstat.refr_us += esp_timer_get_time() - t0;
    }
}

static void drain(term_win_t *tw)
{
    size_t done = 0;
    char   chunk[2048];

    for (;;) {
        xSemaphoreTake(tw->ring_lock, portMAX_DELAY);
        size_t n = ring_used(tw);
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        for (size_t i = 0; i < n; i++) {
            chunk[i] = (char)tw->ring[(tw->tail + i) % RING];
        }
        tw->tail = (tw->tail + n) % RING;
        const bool more = ring_used(tw) > 0;
        xSemaphoreGive(tw->ring_lock);
        if (n > 0) {
            xSemaphoreGive(tw->ring_space);
            catch_up(tw);
        }
        feed(tw, chunk, n);
        done += n;
        if (!more || n == 0) {
            break;
        }
        if (done >= DRAIN_MAX) {
            if (tw->drain_timer != NULL) {
                lv_timer_resume(tw->drain_timer);
            }
            break;
        }
    }
    if (tw->v.vs != NULL) {
        vterm_screen_flush_damage(tw->v.vs);
    }
    flush_out(tw);
}

/* espix_term's raw output. On the desktop's own task (an echo) it goes in directly, after what waits. */
static void raw_write(void *ctx, const char *data, size_t len)
{
    term_win_t *tw = ctx;
    const bool  here = desk_is_task();

    if (here && tw->busy == 0) {
        drain(tw);
        catch_up(tw);
        feed(tw, data, len);
        if (tw->v.vs != NULL) {
            vterm_screen_flush_damage(tw->v.vs);
        }
        flush_out(tw);
        return;
    }
    while (len > 0 && !tw->closing) {
        xSemaphoreTake(tw->ring_lock, portMAX_DELAY);
        size_t room = RING - 1 - ring_used(tw);
        if (room > len) {
            room = len;
        }
        for (size_t i = 0; i < room; i++) {
            tw->ring[(tw->head + i) % RING] = (uint8_t)data[i];
        }
        tw->head = (tw->head + room) % RING;
        if (room > 0 && !tw->drain_posted) {
            tw->drain_posted = espix_desktop_post(drain_call, tw);
        }
        xSemaphoreGive(tw->ring_lock);
        data += room;
        len  -= room;
        if (len > 0) {
            if (here) {
                break;              /* this task empties the ring: it cannot wait for itself */
            }
            (void)xSemaphoreTake(tw->ring_space, pdMS_TO_TICKS(100));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

static lv_color_t c565(uint16_t v)
{
    return lv_color_make((uint8_t)((v >> 8) & 0xF8), (uint8_t)((v >> 3) & 0xFC), (uint8_t)(v << 3));
}

static void fill(lv_layer_t *layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, lv_color_t c, lv_opa_t opa)
{
    if (x2 < x1 || y2 < y1) {
        return;
    }
    lv_draw_fill_dsc_t d;
    lv_draw_fill_dsc_init(&d);
    d.color = c;
    d.opa   = opa;
    const lv_area_t a = { x1, y1, x2, y2 };
    lv_draw_fill(layer, &d, &a);
}

/* espix_vt's shapes, filled by LVGL. */
static void shape_fill(void *ctx, int x1, int y1, int x2, int y2, uint16_t c, uint8_t opa)
{
    fill((lv_layer_t *)ctx, x1, y1, x2, y2, c565(c), (lv_opa_t)opa);
}

/* A screen row, or a scrollback row, as cells to draw. */
static void row_cells(term_win_t *tw, int line, espix_vt_cell_t *out)
{
    if (line < 0) {
        const int        idx = (tw->sb_first + tw->sb_n + line) % tw->sb_max;
        const sb_cell_t *sb  = tw->sb + (size_t)idx * tw->sb_cols;

        for (int c = 0; c < tw->cols; c++) {
            if (c < tw->sb_cols) {
                out[c] = (espix_vt_cell_t){ sb[c].ch, sb[c].fg, sb[c].bg, sb[c].attr, sb[c].width };
            } else {
                out[c] = (espix_vt_cell_t){ ' ', 0, 0, ESPIX_VT_DEFAULT_BG, 1 };
            }
        }
        return;
    }
    for (int c = 0; c < tw->cols; c++) {
        espix_vt_cell(&tw->v, line, c, &out[c]);
    }
}

static bool drawn_by_font(const lv_font_t *f, uint32_t cp)
{
    lv_font_glyph_dsc_t g;

    return cp < 0x100 || lv_font_get_glyph_dsc(f, &g, cp, 0);
}

static size_t utf8(uint32_t cp, char *out)
{
    if (cp < 0x80)    { out[0] = (char)cp; return 1; }
    if (cp < 0x800)   { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void text_run(lv_layer_t *layer, int32_t x, int32_t y, int n, const char *txt,
                     const lv_font_t *font, lv_color_t c, bool underline)
{
    lv_draw_label_dsc_t d;

    lv_draw_label_dsc_init(&d);
    d.text       = txt;
    d.text_local = 1;
    d.font       = font;
    d.color      = c;
    d.flag       = LV_TEXT_FLAG_EXPAND;
    const lv_area_t a = { x, y, x + n * CW - 1, y + CH - 1 };
    lv_draw_label(layer, &d, &a);
    if (underline) {
        fill(layer, x, y + CH - 3, x + n * CW - 1, y + CH - 3, c, LV_OPA_COVER);
    }
}

static void draw_row(term_win_t *tw, lv_layer_t *layer, int32_t x0, int32_t y, int line)
{
    espix_vt_cell_t cells[LINE_MAX_COLS];

    row_cells(tw, line, cells);

    /* Backgrounds first, in runs; the default one is the widget's own. */
    for (int c = 0; c < tw->cols; ) {
        int e = c + 1;
        while (e < tw->cols && cells[e].bg == cells[c].bg
               && (cells[e].attr & ESPIX_VT_DEFAULT_BG) == (cells[c].attr & ESPIX_VT_DEFAULT_BG)) {
            e++;
        }
        if (!(cells[c].attr & ESPIX_VT_DEFAULT_BG)) {
            fill(layer, x0 + c * CW, y, x0 + e * CW - 1, y + CH - 1, c565(cells[c].bg), LV_OPA_COVER);
        }
        c = e;
    }

    char txt[LINE_MAX_COLS * 4 + 1];
    for (int c = 0; c < tw->cols; ) {
        const espix_vt_cell_t    *a    = &cells[c];
        const lv_font_t *font = (a->attr & ESPIX_VT_BOLD) ? &espix_font_term_bold : &espix_font_term;

        if (espix_vt_shape(a->ch)) {
            espix_vt_draw_shape(a->ch, x0 + c * CW, y, CW, CH, a->fg, shape_fill, layer);
            c++;
            continue;
        }
        if (a->ch == ' ' || !drawn_by_font(font, a->ch)) {
            c += (a->width > 1) ? a->width : 1;
            continue;
        }
        /* A run of one colour and weight, each glyph a cell wide. */
        size_t n = 0;
        int    e = c;
        while (e < tw->cols && cells[e].fg == a->fg && cells[e].attr == a->attr && cells[e].width == 1
               && cells[e].ch != 0 && !espix_vt_shape(cells[e].ch)
               && (cells[e].ch == ' ' || drawn_by_font(font, cells[e].ch))) {
            n += utf8(cells[e].ch, txt + n);
            e++;
        }
        if (e == c) {
            n = utf8(a->ch, txt);
            e = c + a->width;
        }
        txt[n] = '\0';
        text_run(layer, x0 + c * CW, y, e - c, txt, font, c565(a->fg), (a->attr & ESPIX_VT_UNDERLINE) != 0);
        c = e;
    }

    /* The cursor: a block over the cell when focused, its outline when not. */
    if (line == tw->cursor.row && line >= 0 && tw->cursor_on && tw->back == 0) {
        const int     col = tw->cursor.col < tw->cols ? tw->cursor.col : tw->cols - 1;
        tw->drawn_cur = (VTermPos){ line, col };
        const int32_t cx  = x0 + col * CW;
        const espix_vt_cell_t *a   = &cells[col];
        lv_color_t    fg  = c565(a->fg);

        if (!tw->focused) {
            fill(layer, cx, y, cx + CW - 1, y, fg, LV_OPA_COVER);
            fill(layer, cx, y + CH - 1, cx + CW - 1, y + CH - 1, fg, LV_OPA_COVER);
            fill(layer, cx, y, cx, y + CH - 1, fg, LV_OPA_COVER);
            fill(layer, cx + CW - 1, y, cx + CW - 1, y + CH - 1, fg, LV_OPA_COVER);
        } else if (tw->cursor_shape == VTERM_PROP_CURSORSHAPE_UNDERLINE) {
            fill(layer, cx, y + CH - 2, cx + CW - 1, y + CH - 1, fg, LV_OPA_COVER);
        } else if (tw->cursor_shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT) {
            fill(layer, cx, y, cx + 1, y + CH - 1, fg, LV_OPA_COVER);
        } else {
            fill(layer, cx, y, cx + CW - 1, y + CH - 1, fg, LV_OPA_COVER);
            if (a->ch != ' ' && a->ch < 0x2500) {
                const size_t n = utf8(a->ch, txt);
                txt[n] = '\0';
                text_run(layer, cx, y, 1, txt, (a->attr & ESPIX_VT_BOLD) ? &espix_font_term_bold : &espix_font_term,
                         (a->attr & ESPIX_VT_DEFAULT_BG) ? lv_color_hex(ESPIX_VT_BG) : c565(a->bg), false);
            }
        }
    }
}

static void view_draw(lv_event_t *e)
{
    term_win_t *tw    = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    const int64_t t0  = esp_timer_get_time();

    if (tw->v.vs == NULL) {
        return;
    }
    const lv_area_t b    = view_box(tw);
    const lv_area_t clip = layer->_clip_area;
    const int32_t   x0   = b.x1 + PAD_X;
    const int32_t   top  = b.y1 + PAD_Y;

    for (int r = 0; r < tw->rows; r++) {
        const int32_t y = top + r * CH;
        if (y + CH <= clip.y1 || y > clip.y2) {
            continue;
        }
        draw_row(tw, layer, x0, y, r - tw->back);
    }

    /* Scrollback's place, when there is any: a thumb in the right padding. */
    if (tw->sb_n > 0) {
        const int32_t h     = lv_area_get_height(&b) - 2 * PAD_Y;
        const int32_t total = tw->sb_n + tw->rows;
        const int32_t th    = LV_MAX(h * tw->rows / total, 12);
        const int32_t ty    = top + (h - th) * (tw->sb_n - tw->back) / tw->sb_n;
        fill(layer, b.x2 - SB_W + 1, ty, b.x2 - 2, ty + th - 1, lv_color_hex(0x6B7078),
             tw->back > 0 ? LV_OPA_COVER : LV_OPA_50);
    }
    s_tstat.draws++;
    s_tstat.draw_us += esp_timer_get_time() - t0;
}

/* ------------------------------------------------------------------ */
/* Scrolling back                                                      */
/* ------------------------------------------------------------------ */

static void scroll_to(term_win_t *tw, int back)
{
    back = LV_CLAMP(0, back, tw->sb_n);
    if (back != tw->back) {
        tw->back = back;
        lv_obj_invalidate(tw->view);
        tw->stale = true;
    }
}

static void view_wheel(lv_event_t *e)
{
    term_win_t *tw = lv_event_get_user_data(e);
    const int  *n  = lv_event_get_param(e);

    scroll_to(tw, tw->back - *n * 3);
}

static void sb_drag(term_win_t *tw, int32_t y)
{
    const lv_area_t b = view_box(tw);
    const int32_t   h = lv_area_get_height(&b) - 2 * PAD_Y;

    if (h > 0) {
        scroll_to(tw, tw->sb_n - (int)((int64_t)(y - b.y1 - PAD_Y) * tw->sb_n / h));
    }
}

static void view_press(lv_event_t *e)
{
    term_win_t     *tw = lv_event_get_user_data(e);
    const lv_area_t b  = view_box(tw);
    lv_point_t      p;

    lv_indev_get_point(lv_indev_active(), &p);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        tw->sb_grab = tw->sb_n > 0 && p.x >= b.x2 - SB_W - 4;
        if (tw->sb_grab) {
            sb_drag(tw, p.y);
        }
        break;
    case LV_EVENT_PRESSING:
        if (tw->sb_grab) {
            sb_drag(tw, p.y);
        }
        break;
    default:
        tw->sb_grab = false;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Keys                                                                */
/* ------------------------------------------------------------------ */

static bool term_key(desk_win_t *w, uint32_t ks, bool down, void *ctx)
{
    (void)w;
    term_win_t *tw = ctx;

    if (espix_vt_modifier(&tw->v, ks, down)) {
        return true;
    }
    if (!down || tw->v.vt == NULL) {
        return true;
    }
    /* Shift+PgUp/PgDn page through the scrollback, as every terminal does. */
    if (tw->v.shift && (ks == 0xFF55 || ks == 0xFF56)) {
        scroll_to(tw, tw->back + (ks == 0xFF55 ? tw->rows - 1 : -(tw->rows - 1)));
        return true;
    }
    scroll_to(tw, 0);

    tw->busy++;
    espix_vt_key(&tw->v, ks);
    tw->busy--;
    flush_out(tw);
    return true;
}

/* ------------------------------------------------------------------ */
/* The window                                                          */
/* ------------------------------------------------------------------ */

static void term_focus(desk_win_t *w, bool on, void *ctx)
{
    (void)w;
    term_win_t *tw = ctx;

    tw->focused = on;
    if (!on) {
        tw->v.ctrl = tw->v.alt = tw->v.shift = false;
    }
    invalidate_cells(tw, tw->cursor.row, tw->cursor.row + 1, tw->cursor.col, tw->cursor.col + 1);
}

static void term_resized(desk_win_t *w, void *ctx)
{
    term_win_t *tw = ctx;
    lv_obj_update_layout(desk_win_content(w));

    const int32_t cw   = lv_obj_get_content_width(desk_win_content(w));
    const int32_t chh  = lv_obj_get_content_height(desk_win_content(w));
    const int     cols = LV_CLAMP(20, (cw - 2 * PAD_X) / CW, LINE_MAX_COLS);
    const int     rows = LV_CLAMP(5, (chh - 2 * PAD_Y) / CH, ESPIX_TERM_MAX_ROWS);

    if (cols == tw->cols && rows == tw->rows) {
        return;
    }
    drain(tw);
    /* libvterm keeps the bottom row where it was and fills the top from scrollback. That is
     * right for a full screen, whose prompt stays at the bottom; one with the prompt higher up
     * keeps its lines at the top instead, as other terminals do. */
    tw->sb_keep = tw->cursor.row < tw->rows - 1;
    tw->cols    = cols;
    tw->rows    = rows;
    tw->busy++;
    vterm_set_size(tw->v.vt, rows, cols);
    tw->sb_keep = false;
    vterm_screen_flush_damage(tw->v.vs);
    tw->busy--;
    flush_out(tw);
    espix_term_resize(tw->term, cols, rows);
    lv_obj_invalidate(tw->view);
    tw->stale = true;
}

/* The term task's last act, queued behind any drain still holding this record. */
static void term_free_call(void *arg)
{
    term_win_t *tw = arg;

    unlink_term(tw);
    if (tw->v.vt != NULL) {
        espix_vt_free(&tw->v);
    }
    heap_caps_free(tw->sb);
    heap_caps_free(tw->ring);
    if (tw->ring_lock != NULL) {
        vSemaphoreDelete(tw->ring_lock);
    }
    if (tw->ring_space != NULL) {
        vSemaphoreDelete(tw->ring_space);
    }
    free(tw);
}

static void term_close(desk_win_t *w, void *ctx)
{
    (void)w;
    term_win_t *tw = ctx;

    tw->closing = true;
    tw->win     = NULL;
    if (tw->drain_timer != NULL) {
        lv_timer_delete(tw->drain_timer);
        tw->drain_timer = NULL;
    }
    if (tw->view != NULL) {
        lv_obj_delete(tw->view);
        tw->view = NULL;
    }
    if (tw->v.vt != NULL) {
        espix_vt_free(&tw->v);
    }
    xSemaphoreGive(tw->ring_space);
    espix_term_stop(tw->term);
}

static const desk_win_ops_t s_ops = {
    .key     = term_key,
    .close   = term_close,
    .resized = term_resized,
    .focus   = term_focus,
};

typedef struct {
    term_win_t       *tw;
    SemaphoreHandle_t done;
} ended_t;

/* The session ended by itself (`exit`): its window goes, before the session is freed. */
static void term_ended_call(void *arg)
{
    ended_t *e = arg;

    if (e->tw->win != NULL && !e->tw->closing) {
        desk_win_close(e->tw->win);
    }
    xSemaphoreGive(e->done);
}

static void term_task(void *arg)
{
    term_win_t      *tw = arg;
    espix_session_t *s  = espix_term_session(tw->term);

    s->name = "term";
    s->uid  = 1000;
    s->gid  = 1000;
    strlcpy(s->user, "esp", sizeof(s->user));
    strlcpy(s->home, "/home/esp", sizeof(s->home));
    espix_term_run(tw->term);

    ended_t *e = calloc(1, sizeof(*e));
    if (e != NULL && (e->done = xSemaphoreCreateBinary()) != NULL) {
        e->tw = tw;
        if (!tw->closing && espix_desktop_post(term_ended_call, e)
            && xSemaphoreTake(e->done, pdMS_TO_TICKS(ENDED_WAIT_MS)) != pdTRUE) {
            e = NULL;               /* still queued, and it holds the record: left to it */
        }
    }
    if (e != NULL) {
        if (e->done != NULL) {
            vSemaphoreDelete(e->done);
        }
        free(e);
    }

    espix_term_t *t = tw->term;
    tw->term = NULL;
    espix_term_free(t);
    if (!espix_desktop_post(term_free_call, tw)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "terminal record left behind");
    }
}

static term_win_t *term_new(void)
{
    term_win_t *tw = calloc(1, sizeof(*tw));

    if (tw == NULL) {
        return NULL;
    }
    tw->cols         = COLS;
    tw->rows         = ROWS;
    tw->cursor_on    = true;
    tw->drawn_cur    = (VTermPos){ -1, 0 };
    tw->cursor_shape = VTERM_PROP_CURSORSHAPE_BLOCK;
    tw->sb_cols      = COLS;
    tw->ring         = heap_caps_malloc(RING, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* A thousand lines where PSRAM is plentiful, a few hundred where it is not. */
    tw->sb_max       = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) >= (8u << 20) ? 1000 : 300;
    tw->sb           = heap_caps_calloc((size_t)tw->sb_max * COLS, sizeof(sb_cell_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    tw->ring_lock    = xSemaphoreCreateMutex();
    tw->ring_space   = xSemaphoreCreateBinary();
    if (tw->ring == NULL || tw->ring_lock == NULL || tw->ring_space == NULL) {
        term_free_call(tw);
        return NULL;
    }
    if (!espix_vt_init(&tw->v, ROWS, COLS, true, &s_screen_cbs, tw, on_output)) {
        term_free_call(tw);
        return NULL;
    }
    return tw;
}

size_t terminal_text(desk_win_t *w, char *out, size_t len)
{
    size_t n = 0;

    for (term_win_t *tw = s_terms; tw != NULL; tw = tw->next) {
        if (tw->win != w || tw->closing || tw->v.vs == NULL) {
            continue;
        }
        char line[LINE_MAX_COLS * 4 + 1];
        for (int r = 0; r < tw->rows && n + 1 < len; r++) {
            size_t got = vterm_screen_get_text(tw->v.vs, line, sizeof(line) - 1,
                                               (VTermRect){ .start_row = r, .end_row = r + 1,
                                                            .start_col = 0, .end_col = tw->cols });
            while (got > 0 && line[got - 1] == ' ') {
                got--;
            }
            line[got] = '\0';
            n += (size_t)snprintf(out + n, len - n, "%s\n", line);
            n = (n < len) ? n : len - 1;
        }
        return n;
    }
    return 0;
}

void terminal_open(const char *cmd)
{
    if (term_count() >= TERM_MAX) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%d terminals already open", TERM_MAX);
        for (term_win_t *t = s_terms; t != NULL; t = t->next) {
            if (!t->closing && t->win != NULL) {
                desk_win_present(t->win);
                return;
            }
        }
        return;
    }
    term_win_t *tw = term_new();
    if (tw == NULL) {
        return;
    }
    tw->win = desk_win_new("Terminal", COLS * CW + 2 * PAD_X, ROWS * CH + 2 * PAD_Y, &s_ops, tw);
    if (tw->win == NULL) {
        term_free_call(tw);
        return;
    }
    lv_obj_t *c = desk_win_content(tw->win);

    tw->view = lv_obj_create(c);
    lv_obj_remove_style_all(tw->view);
    lv_obj_set_size(tw->view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(tw->view, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tw->view, lv_color_hex(ESPIX_VT_BG), 0);
    lv_obj_set_scrollable(tw->view, false);
    lv_obj_set_clickable(tw->view, true);
    lv_obj_add_event_cb(tw->view, view_draw, LV_EVENT_DRAW_MAIN, tw);
    lv_obj_add_event_cb(tw->view, view_wheel, (lv_event_code_t)espix_lv_event_wheel(), tw);
    lv_obj_add_event_cb(tw->view, view_press, LV_EVENT_PRESSED, tw);
    lv_obj_add_event_cb(tw->view, view_press, LV_EVENT_PRESSING, tw);
    lv_obj_add_event_cb(tw->view, view_press, LV_EVENT_RELEASED, tw);
    tw->focused = (desk_win_focused() == tw->win);
    tw->drain_timer = lv_timer_create(drain_tick, DRAIN_US / 1000, tw);
    lv_timer_pause(tw->drain_timer);

    const espix_term_view_t view = { .ctx = tw, .write = raw_write };
    tw->term = espix_term_new(&view, COLS, ROWS, "esp");
    if (tw->term == NULL) {
        desk_win_close(tw->win);
        term_free_call(tw);
        return;
    }
    espix_term_once(tw->term);
    if (cmd != NULL && cmd[0] != '\0') {
        espix_term_feed(tw->term, cmd);
    }
    tw->next = s_terms;
    s_terms  = tw;

    TaskHandle_t task = NULL;
    if (espix_kthread_start(&(const espix_kthread_t){
            .name = "espix:term", .fn = term_task, .arg = tw, .stack = 8192,
            .priority = 4, .core = tskNO_AFFINITY }, &task) != ESP_OK || task == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no task for a terminal");
        espix_term_free(tw->term);
        tw->term = NULL;
        desk_win_close(tw->win);
        term_free_call(tw);
    }
}
