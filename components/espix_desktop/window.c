/*
 * Windows: a layer, an LVGL display drawing into the layer's surface, and the chrome --
 * title bar and buttons -- drawn by LVGL into the same surface, so composing a window is
 * one blit and moving it is a blit somewhere else.
 *
 * A window is mapped (shown) once LVGL has drawn it, never before: a surface holds nothing
 * until its first frame.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "espix_fonts.h"
#include "espix_icons.h"
#include "espix_kernel.h"

#include "desk.h"

#define TAG "desktop"

#define WIN_MIN_W 160
#define WIN_MIN_H (DESK_TITLE_H + 40)
#define BTN_W     26
#define FRAME_H   (DESK_BORDER + DESK_TITLE_H)  /* a frame-only window's surface */
#define NO_LIMIT  (1 << 20)

/* An edge's grab zone, inside the 1-pixel border; a corner's reaches this far along both edges. */
#define EDGE_IN     3
#define EDGE_CORNER 14

enum { BTN_MIN, BTN_MAX, BTN_CLOSE, BTN_N };

struct desk_win {
    desk_layer_t    *layer;
    espix_surface_t *surf;
    lv_display_t    *disp;
    lv_obj_t        *frame, *bar, *title, *btn[BTN_N], *content;

    char     title_txt[ESPIX_WINDOW_TITLE_MAX];
    uint32_t seq;
    bool     mapped;            /* LVGL has drawn it once */
    bool     hidden;            /* minimised */
    bool     closing;
    bool     maxed, fs;
    bool     fixed;             /* its size is the owner's */
    bool     frame_only;        /* its surface is the title bar; the content is the overlay */
    int      fw, fh;            /* a frame-only window's size */
    int      min_cw, min_ch, max_cw, max_ch;    /* the owner's limits on the content, 0 for none */
    espix_rect_t rest, fs_rest;

    const desk_win_ops_t *ops;
    void                 *ctx;

    espix_rect_t         ov;    /* content coordinates */
    desk_overlay_fn      ov_fn;
    desk_overlay_jpeg_fn ov_jpeg;
    void                *ov_ctx;
    espix_rect_t         ov_over;

    desk_win_t *next;
};

static desk_win_t *s_first;
static desk_win_t *s_focus;
static uint32_t    s_seq;

static void win_style_focus(desk_win_t *w, bool on);
static void win_sync_panel(void);

/* ------------------------------------------------------------------ */
/* The list                                                            */
/* ------------------------------------------------------------------ */

desk_win_t *desk_win_first(void)
{
    desk_win_t *w = s_first;

    while (w != NULL && w->closing) {
        w = w->next;
    }
    return w;
}

desk_win_t *desk_win_next(desk_win_t *w)
{
    for (w = (w != NULL) ? w->next : NULL; w != NULL && w->closing; w = w->next) {
    }
    return w;
}

int desk_win_count(void)
{
    int n = 0;

    for (desk_win_t *w = desk_win_first(); w != NULL; w = desk_win_next(w)) {
        n++;
    }
    return n;
}

desk_win_t *desk_win_focused(void)
{
    return s_focus;
}

desk_win_t *desk_win_of_layer(desk_layer_t *l)
{
    if (l == NULL || comp_layer_band(l) != DESK_BAND_WIN) {
        return NULL;
    }
    desk_win_t *w = comp_layer_owner(l);
    return (w != NULL && !w->closing) ? w : NULL;
}

static void list_remove(desk_win_t *w)
{
    for (desk_win_t **p = &s_first; *p != NULL; p = &(*p)->next) {
        if (*p == w) {
            *p = w->next;
            return;
        }
    }
}

static void list_append(desk_win_t *w)
{
    desk_win_t **p = &s_first;

    while (*p != NULL) {
        p = &(*p)->next;
    }
    *p = w;
}

/* The top visible window, which takes the focus when the focused one goes. */
static desk_win_t *top_visible(void)
{
    return desk_win_of_layer(comp_layer_top(DESK_BAND_WIN));
}

/* ------------------------------------------------------------------ */
/* Accessors                                                           */
/* ------------------------------------------------------------------ */

lv_obj_t     *desk_win_content(desk_win_t *w) { return w->content; }
lv_display_t *desk_win_display(desk_win_t *w) { return w->disp; }
desk_layer_t *desk_win_layer(desk_win_t *w)   { return w->layer; }
const char   *desk_win_title(const desk_win_t *w) { return w->title_txt; }
bool          desk_win_fullscreen(const desk_win_t *w) { return w != NULL && w->fs; }
bool          desk_win_hidden(const desk_win_t *w) { return w->hidden; }
bool          desk_win_maxed(const desk_win_t *w) { return w->maxed; }

lv_group_t *desk_win_group(desk_win_t *w)
{
    return espix_lv_group(w->disp);
}

espix_rect_t desk_win_rect(const desk_win_t *w)
{
    return comp_layer_rect(w->layer);
}

espix_rect_t desk_win_content_rect(desk_win_t *w)
{
    lv_area_t a;

    if (w->frame_only) {
        return (espix_rect_t){ DESK_BORDER, FRAME_H, w->fw - 2 * DESK_BORDER, w->fh - FRAME_H - DESK_BORDER };
    }

    lv_obj_update_layout(w->content);
    lv_obj_get_coords(w->content, &a);
    return (espix_rect_t){ a.x1, a.y1, lv_area_get_width(&a), lv_area_get_height(&a) };
}

void desk_win_set_title(desk_win_t *w, const char *title)
{
    snprintf(w->title_txt, sizeof(w->title_txt), "%s", title != NULL ? title : "");
    lv_label_set_text(w->title, w->title_txt);
    win_sync_panel();
}

/* ------------------------------------------------------------------ */
/* Drawing and mapping                                                 */
/* ------------------------------------------------------------------ */

static void win_drawn(void *ctx, espix_rect_t r)
{
    desk_win_t *w = ctx;

    if (w->layer == NULL || w->closing) {
        return;
    }
    if (!w->mapped) {
        if (!lv_display_flush_is_last(w->disp)) {
            return;
        }
        w->mapped = true;
        if (!w->hidden) {
            comp_layer_show(w->layer, true);
        }
        return;
    }
    comp_layer_damage(w->layer, r);
}

static void win_apply_overlay(desk_win_t *w)
{
    if (w->ov_fn == NULL) {
        comp_layer_set_overlay(w->layer, (espix_rect_t){ 0, 0, 0, 0 }, NULL, NULL, NULL);
        return;
    }
    const espix_rect_t c = desk_win_content_rect(w);

    comp_layer_set_overlay(w->layer, (espix_rect_t){ c.x + w->ov.x, c.y + w->ov.y, w->ov.w, w->ov.h },
                           w->ov_fn, w->ov_jpeg, w->ov_ctx);
    comp_layer_set_overlay_over(w->layer, desk_rect_empty(w->ov_over)
                                ? w->ov_over
                                : (espix_rect_t){ c.x + w->ov_over.x, c.y + w->ov_over.y,
                                                  w->ov_over.w, w->ov_over.h });
}

void desk_win_set_overlay(desk_win_t *w, espix_rect_t r, desk_overlay_fn fn,
                          desk_overlay_jpeg_fn jpeg, void *ctx)
{
    w->ov      = r;
    w->ov_fn   = fn;
    w->ov_jpeg = jpeg;
    w->ov_ctx  = ctx;
    win_apply_overlay(w);
}

void desk_win_set_overlay_over(desk_win_t *w, espix_rect_t r)
{
    w->ov_over = r;
    win_apply_overlay(w);
}

void desk_win_damage(desk_win_t *w, espix_rect_t r)
{
    desk_lock();
    if (w != NULL && !w->closing && w->mapped) {
        const espix_rect_t c = desk_win_content_rect(w);
        comp_layer_damage(w->layer, (espix_rect_t){ c.x + r.x, c.y + r.y, r.w, r.h });
    }
    desk_unlock();
}

void desk_win_scroll(desk_win_t *w, espix_rect_t r, int dy)
{
    if (w == NULL || w->closing || !w->mapped || dy == 0) {
        return;
    }
    const int   sw = espix_surface_width(w->surf);
    const int   sh = espix_surface_height(w->surf);
    espix_px_t *px = espix_surface_pixels(w->surf);

    r = desk_rect_meet(r, (espix_rect_t){ 0, 0, sw, sh });
    if (desk_rect_empty(r) || r.y - dy < 0 || r.y + r.h - dy > sh) {
        return;
    }
    /* What is waiting to reach the canvas goes now, from the rows as they were. */
    comp_flush();

    const size_t bytes = (size_t)r.w * sizeof(espix_px_t);
    if (dy < 0) {
        for (int y = r.y; y < r.y + r.h; y++) {
            memmove(px + (size_t)y * sw + r.x, px + (size_t)(y - dy) * sw + r.x, bytes);
        }
    } else {
        for (int y = r.y + r.h - 1; y >= r.y; y--) {
            memmove(px + (size_t)y * sw + r.x, px + (size_t)(y - dy) * sw + r.x, bytes);
        }
    }
    comp_layer_scrolled(w->layer, r, dy);
}

/* ------------------------------------------------------------------ */
/* Chrome                                                              */
/* ------------------------------------------------------------------ */

static void btn_async(void *arg)
{
    desk_win_t *w = arg;
    const int   which = w->bar != NULL ? (int)(intptr_t)lv_obj_get_user_data(w->bar) : -1;

    lv_obj_set_user_data(w->bar, (void *)(intptr_t)-1);
    if (w->closing) {
        return;
    }
    switch (which) {
    case BTN_MIN:   desk_win_minimize(w); break;
    case BTN_MAX:   desk_win_toggle_max(w); break;
    case BTN_CLOSE:
        if (w->ops == NULL || w->ops->close_request == NULL || !w->ops->close_request(w, w->ctx)) {
            desk_win_close(w);
        }
        break;
    default:        break;
    }
}

/* A button acts once the press is over, outside LVGL's event: it may resize or delete the display. */
static void btn_clicked(lv_event_t *e)
{
    desk_win_t *w = lv_event_get_user_data(e);
    lv_obj_t   *b = lv_event_get_target_obj(e);

    for (int i = 0; i < BTN_N; i++) {
        if (w->btn[i] == b) {
            lv_obj_set_user_data(w->bar, (void *)(intptr_t)i);
            lv_async_call(btn_async, w);
        }
    }
}

static lv_obj_t *chrome_button(desk_win_t *w, const char *icon, bool danger)
{
    lv_obj_t *b = lv_button_create(w->bar);

    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, BTN_W, DESK_TITLE_H - 6);
    lv_obj_set_style_radius(b, 4, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_set_style_bg_color(b, danger ? desk_pal.danger : desk_pal.hover, LV_STATE_HOVERED);
    lv_obj_set_scroll_on_focus(b, false);

    lv_obj_t *i = theme_icon(b, icon, 16);
    lv_obj_set_style_text_color(i, desk_pal.text, 0);
    lv_obj_center(i);
    lv_obj_add_event_cb(b, btn_clicked, LV_EVENT_CLICKED, w);
    return b;
}

static void chrome_build(desk_win_t *w)
{
    w->frame = lv_display_get_screen_active(w->disp);
    lv_obj_set_style_border_width(w->frame, DESK_BORDER, 0);
    lv_obj_set_style_border_color(w->frame, desk_pal.edge, 0);
    if (w->frame_only) {
        lv_obj_set_style_border_side(w->frame, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_RIGHT, 0);
    }
    lv_obj_set_flex_flow(w->frame, LV_FLEX_FLOW_COLUMN);

    w->bar = lv_obj_create(w->frame);
    lv_obj_remove_style_all(w->bar);
    lv_obj_set_size(w->bar, LV_PCT(100), DESK_TITLE_H);
    lv_obj_set_style_bg_opa(w->bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(w->bar, desk_pal.title, 0);
    lv_obj_set_style_pad_left(w->bar, 10, 0);
    lv_obj_set_style_pad_right(w->bar, 3, 0);
    lv_obj_set_style_pad_column(w->bar, 2, 0);
    lv_obj_set_flex_flow(w->bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(w->bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(w->bar, false);
    lv_obj_set_user_data(w->bar, (void *)(intptr_t)-1);

    w->title = lv_label_create(w->bar);
    lv_obj_set_flex_grow(w->title, 1);
    lv_label_set_long_mode(w->title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(w->title, &espix_font_ui_bold_14, 0);
    lv_label_set_text(w->title, w->title_txt);

    w->btn[BTN_MIN]   = chrome_button(w, ESPIX_ICON_MINUS, false);
    w->btn[BTN_MAX]   = chrome_button(w, ESPIX_ICON_SQUARE, false);
    w->btn[BTN_CLOSE] = chrome_button(w, ESPIX_ICON_X, true);

    w->content = lv_obj_create(w->frame);
    lv_obj_remove_style_all(w->content);
    lv_obj_add_style(w->content, theme_style_panel(), 0);
    lv_obj_add_style(w->content, theme_style_scrollbar(), LV_PART_SCROLLBAR);
    lv_obj_set_width(w->content, LV_PCT(100));
    lv_obj_set_flex_grow(w->content, 1);
    lv_obj_set_scrollable(w->content, false);

    win_style_focus(w, false);
}

static void win_style_focus(desk_win_t *w, bool on)
{
    lv_obj_set_style_text_color(w->title, on ? desk_pal.text : desk_pal.text_dim, 0);
    lv_obj_set_style_bg_color(w->bar, on ? lv_color_hex(0x31353E) : desk_pal.title, 0);
    lv_obj_set_style_border_color(w->frame, on ? desk_pal.title_focus : desk_pal.edge, 0);
    if (w->frame_only && w->layer != NULL) {
        comp_layer_set_rim(w->layer, lv_color_to_u16(on ? desk_pal.title_focus : desk_pal.edge));
    }
}

bool desk_win_title_hit(desk_win_t *w, int x, int y)
{
    if (w == NULL || w->fs) {
        return false;
    }
    lv_point_t pt = { x, y };
    lv_obj_t  *o  = lv_indev_search_obj(w->frame, &pt);

    return o == w->bar || o == w->title;
}

/* ------------------------------------------------------------------ */
/* Life                                                                */
/* ------------------------------------------------------------------ */

/* Where a new window goes: right of the icons, a step down and across from the last. */
static void place(int w, int h, int *x, int *y)
{
    const int cw = desk_canvas_w();
    const int wh = shell_work_h();
    const int n  = desk_win_count() % 8;

    *x = 120 + n * 24;
    *y = 32 + n * 24;
    if (*x + w > cw) { *x = cw - w; }
    if (*y + h > wh) { *y = wh - h; }
    if (*x < 0)      { *x = 0; }
    if (*y < 0)      { *y = 0; }
}

static desk_win_t *win_new(const char *title, int cw, int ch, const desk_win_ops_t *ops, void *ctx,
                           bool frame_only)
{
    int w = cw + 2 * DESK_BORDER;
    int h = ch + DESK_TITLE_H + 2 * DESK_BORDER;

    if (w < WIN_MIN_W) { w = WIN_MIN_W; }
    if (h < WIN_MIN_H) { h = WIN_MIN_H; }
    if (w > desk_canvas_w())  { w = desk_canvas_w(); }
    if (h > shell_work_h())   { h = shell_work_h(); }

    desk_win_t *win = calloc(1, sizeof(*win));
    if (win == NULL) {
        return NULL;
    }
    win->frame_only = frame_only;
    win->fw         = w;
    win->fh         = h;
    win->surf       = espix_surface_new(w, frame_only ? FRAME_H : h);
    if (win->surf == NULL) {
        free(win);
        return NULL;
    }
    win->disp = espix_lv_display_new(win->surf, win_drawn, win);
    if (win->disp == NULL) {
        espix_surface_free(win->surf);
        free(win);
        return NULL;
    }
    snprintf(win->title_txt, sizeof(win->title_txt), "%s", title != NULL ? title : "");
    win->ops = ops;
    win->ctx = ctx;
    win->seq = ++s_seq;
    theme_apply(win->disp);
    chrome_build(win);

    int x, y;
    place(w, h, &x, &y);
    win->layer = comp_layer_new(DESK_BAND_WIN, x, y, win->surf, win);
    if (win->layer == NULL) {
        espix_lv_display_delete(win->disp);
        espix_surface_free(win->surf);
        free(win);
        return NULL;
    }
    if (frame_only) {
        comp_layer_set_extent(win->layer, w, h);
        comp_layer_set_rim(win->layer, lv_color_to_u16(desk_pal.edge));
    }
    list_append(win);
    desk_win_focus(win);
    return win;
}

desk_win_t *desk_win_new(const char *title, int cw, int ch, const desk_win_ops_t *ops, void *ctx)
{
    return win_new(title, cw, ch, ops, ctx, false);
}

desk_win_t *desk_win_new_frame(const char *title, int cw, int ch, const desk_win_ops_t *ops, void *ctx)
{
    return win_new(title, cw, ch, ops, ctx, true);
}

static void win_destroy(void *arg)
{
    desk_win_t *w = arg;

    comp_layer_free(w->layer);
    espix_lv_display_delete(w->disp);
    espix_surface_free(w->surf);
    list_remove(w);
    free(w);
}

void desk_win_close(desk_win_t *w)
{
    if (w == NULL || w->closing) {
        return;
    }
    w->closing = true;
    comp_layer_show(w->layer, false);
    if (w->ops != NULL && w->ops->close != NULL) {
        w->ops->close(w, w->ctx);
    }
    if (s_focus == w) {
        desk_win_focus(top_visible());
    }
    win_sync_panel();
    lv_async_call(win_destroy, w);
}

void desk_win_close_all(void)
{
    while (s_first != NULL) {
        desk_win_t *w = s_first;

        if (!w->closing) {
            w->closing = true;
            if (w->ops != NULL && w->ops->close != NULL) {
                w->ops->close(w, w->ctx);
            }
        }
        lv_async_call_cancel(win_destroy, w);
        win_destroy(w);
    }
    s_focus = NULL;
}

/* ------------------------------------------------------------------ */
/* Focus, stacking, states                                             */
/* ------------------------------------------------------------------ */

/* The panel hides under a fullscreen window on top, and the taskbar shows the windows. */
static void win_sync_panel(void)
{
    const desk_win_t *top = top_visible();

    shell_panel_show(top == NULL || !top->fs);
    shell_windows_changed();
}

void desk_win_focus(desk_win_t *w)
{
    if (w != NULL && (w->closing || w->hidden)) {
        return;
    }
    if (s_focus != w) {
        desk_win_t *was = s_focus;

        s_focus = w;
        if (was != NULL) {
            win_style_focus(was, false);
            if (!was->closing && was->ops != NULL && was->ops->focus != NULL) {
                was->ops->focus(was, false, was->ctx);
            }
        }
        if (w != NULL) {
            win_style_focus(w, true);
            if (w->ops != NULL && w->ops->focus != NULL) {
                w->ops->focus(w, true, w->ctx);
            }
        }
    }
    win_sync_panel();
}

void desk_win_present(desk_win_t *w)
{
    if (w == NULL || w->closing) {
        return;
    }
    if (w->hidden) {
        w->hidden = false;
        if (w->mapped) {
            comp_layer_show(w->layer, true);
        }
    }
    comp_layer_raise(w->layer);
    desk_win_focus(w);
}

void desk_win_minimize(desk_win_t *w)
{
    if (w == NULL || w->hidden) {
        return;
    }
    w->hidden = true;
    comp_layer_show(w->layer, false);
    if (s_focus == w) {
        desk_win_focus(top_visible());
    }
    win_sync_panel();
}

bool desk_win_resize(desk_win_t *w, int x, int y, int width, int height)
{
    if (w == NULL || w->closing) {
        return false;
    }
    const int cw = desk_canvas_w();
    const int ch = w->fs ? desk_canvas_h() : shell_work_h();
    int       mw, mh, xw, xh;

    desk_win_min_size(w, &mw, &mh);
    desk_win_max_size(w, &xw, &xh);
    if (width > xw)  { width = xw; }
    if (height > xh) { height = xh; }
    if (width > cw)  { width = cw; }
    if (height > ch) { height = ch; }
    if (width < mw || height < mh) {
        return false;
    }
    const espix_rect_t was = desk_win_rect(w);
    if (was.x == x && was.y == y && was.w == width && was.h == height) {
        return true;
    }
    if (was.w == width && was.h == height) {
        comp_layer_move(w->layer, x, y);
        return true;
    }
    /* The owner's content first: a frame-only window's is the bigger part. */
    const bool asks = w->frame_only && w->ops != NULL && w->ops->resizing != NULL;
    if (asks && !w->ops->resizing(w, width - 2 * DESK_BORDER, height - FRAME_H - DESK_BORDER, w->ctx)) {
        return false;
    }
    espix_surface_t *s = espix_surface_new(width, w->frame_only ? FRAME_H : height);
    if (s == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no room for a %dx%d window", width, height);
        if (asks) {
            (void)w->ops->resizing(w, was.w - 2 * DESK_BORDER, was.h - FRAME_H - DESK_BORDER, w->ctx);
        }
        return false;
    }
    espix_surface_t *old = w->surf;

    desk_lock();
    espix_lv_display_set_surface(w->disp, s);
    w->surf = s;
    w->fw   = width;
    w->fh   = height;
    if (w->ops != NULL && w->ops->resized != NULL) {
        w->ops->resized(w, w->ctx);
    }
    lv_refr_now(w->disp);
    comp_layer_set_surface(w->layer, s, x, y);
    if (w->frame_only) {
        comp_layer_set_extent(w->layer, width, height);
    }
    win_apply_overlay(w);
    desk_unlock();
    espix_surface_free(old);
    return true;
}

void desk_win_toggle_max(desk_win_t *w)
{
    if (w == NULL || w->fs || w->fixed) {
        return;
    }
    if (w->maxed) {
        if (desk_win_resize(w, w->rest.x, w->rest.y, w->rest.w, w->rest.h)) {
            w->maxed = false;
        }
        return;
    }
    const espix_rect_t rest = desk_win_rect(w);

    if (desk_win_resize(w, 0, 0, desk_canvas_w(), shell_work_h())) {
        w->rest  = rest;
        w->maxed = true;
    }
}

void desk_win_set_fullscreen(desk_win_t *w, bool on)
{
    if (w == NULL || w->fs == on || w->frame_only) {
        return;
    }
    if (on) {
        w->fs_rest = desk_win_rect(w);
        w->fs      = true;
        lv_obj_set_hidden(w->bar, true);
        lv_obj_set_style_border_width(w->frame, 0, 0);
        comp_layer_raise(w->layer);
        if (!desk_win_resize(w, 0, 0, desk_canvas_w(), desk_canvas_h())) {
            lv_obj_invalidate(w->frame);
        }
    } else {
        w->fs = false;
        lv_obj_set_hidden(w->bar, false);
        lv_obj_set_style_border_width(w->frame, DESK_BORDER, 0);
        if (!desk_win_resize(w, w->fs_rest.x, w->fs_rest.y, w->fs_rest.w, w->fs_rest.h)) {
            lv_obj_invalidate(w->frame);
        }
    }
    win_apply_overlay(w);
    win_sync_panel();
}

int desk_win_edges_at(desk_win_t *w, int x, int y)
{
    if (w == NULL || w->closing || w->hidden || w->fixed || w->fs || w->maxed) {
        return 0;
    }
    const espix_rect_t r = desk_win_rect(w);

    if (x < r.x - DESK_EDGE_OUT || x >= r.x + r.w + DESK_EDGE_OUT
        || y < r.y - DESK_EDGE_OUT || y >= r.y + r.h + DESK_EDGE_OUT) {
        return 0;
    }
    int e = 0;
    if (x < r.x + EDGE_IN) {
        e |= DESK_EDGE_L;
    } else if (x >= r.x + r.w - EDGE_IN) {
        e |= DESK_EDGE_R;
    }
    if (y < r.y + EDGE_IN) {
        e |= DESK_EDGE_T;
    } else if (y >= r.y + r.h - EDGE_IN) {
        e |= DESK_EDGE_B;
    }
    if (e & (DESK_EDGE_L | DESK_EDGE_R)) {
        e |= (y < r.y + EDGE_CORNER) ? DESK_EDGE_T : (y >= r.y + r.h - EDGE_CORNER) ? DESK_EDGE_B : 0;
    }
    if (e & (DESK_EDGE_T | DESK_EDGE_B)) {
        e |= (x < r.x + EDGE_CORNER) ? DESK_EDGE_L : (x >= r.x + r.w - EDGE_CORNER) ? DESK_EDGE_R : 0;
    }
    return e;
}

void desk_win_min_size(const desk_win_t *w, int *mw, int *mh)
{
    const int lw = w->min_cw + 2 * DESK_BORDER;
    const int lh = w->min_ch + FRAME_H + DESK_BORDER;

    *mw = (w->min_cw > 0 && lw > WIN_MIN_W) ? lw : WIN_MIN_W;
    *mh = (w->min_ch > 0 && lh > WIN_MIN_H) ? lh : WIN_MIN_H;
}

void desk_win_max_size(const desk_win_t *w, int *mw, int *mh)
{
    *mw = (w->max_cw > 0) ? w->max_cw + 2 * DESK_BORDER : NO_LIMIT;
    *mh = (w->max_ch > 0) ? w->max_ch + FRAME_H + DESK_BORDER : NO_LIMIT;
}

void desk_win_set_limits(desk_win_t *w, int min_cw, int min_ch, int max_cw, int max_ch)
{
    w->min_cw = (min_cw > 0) ? min_cw : 0;
    w->min_ch = (min_ch > 0) ? min_ch : 0;
    w->max_cw = (max_cw > 0) ? ((max_cw > w->min_cw) ? max_cw : w->min_cw) : 0;
    w->max_ch = (max_ch > 0) ? ((max_ch > w->min_ch) ? max_ch : w->min_ch) : 0;

    const espix_rect_t r = desk_win_rect(w);
    int mw, mh, xw, xh;
    int nw = r.w, nh = r.h;

    desk_win_min_size(w, &mw, &mh);
    desk_win_max_size(w, &xw, &xh);
    nw = (nw < mw) ? mw : (nw > xw) ? xw : nw;
    nh = (nh < mh) ? mh : (nh > xh) ? xh : nh;
    if (nw != r.w || nh != r.h) {
        (void)desk_win_resize(w, r.x, r.y, nw, nh);
    }
}

void desk_win_set_fixed(desk_win_t *w)
{
    w->fixed = true;
    lv_obj_set_hidden(w->btn[BTN_MAX], true);
}

bool desk_win_takes_pointer(desk_win_t *w, int x, int y)
{
    if (w == NULL || w->closing || w->ops == NULL || w->ops->pointer == NULL) {
        return false;
    }
    const espix_rect_t c = desk_win_content_rect(w);
    return desk_rect_has(c, x, y);
}

void desk_win_pointer(desk_win_t *w, int x, int y, uint8_t buttons)
{
    if (w != NULL && !w->closing && w->ops != NULL && w->ops->pointer != NULL) {
        const espix_rect_t c = desk_win_content_rect(w);
        w->ops->pointer(w, x - c.x, y - c.y, buttons, w->ctx);
    }
}

void desk_win_leave(desk_win_t *w)
{
    if (w != NULL && !w->closing && w->ops != NULL && w->ops->leave != NULL) {
        w->ops->leave(w, w->ctx);
    }
}

void desk_win_hover(desk_win_t *w, int x, int y)
{
    if (w != NULL && !w->closing && w->ops != NULL && w->ops->hover != NULL) {
        w->ops->hover(w, x, y, w->ctx);
    }
}

bool desk_win_raw_key(desk_win_t *w, uint32_t keysym, bool down)
{
    return w != NULL && !w->closing && w->ops != NULL && w->ops->key != NULL
        && w->ops->key(w, keysym, down, w->ctx);
}

/* The canvas changed size: fullscreen and maximised windows follow it, the rest stay reachable. */
void desk_win_canvas_resized(void)
{
    const int cw = desk_canvas_w();
    const int ch = desk_canvas_h();

    for (desk_win_t *w = desk_win_first(); w != NULL; w = desk_win_next(w)) {
        espix_rect_t r = desk_win_rect(w);

        if (w->fs) {
            (void)desk_win_resize(w, 0, 0, cw, ch);
            continue;
        }
        if (w->maxed) {
            (void)desk_win_resize(w, 0, 0, cw, shell_work_h());
            continue;
        }
        if (r.w > cw || r.h > shell_work_h()) {
            (void)desk_win_resize(w, 0, 0, r.w > cw ? cw : r.w,
                                  r.h > shell_work_h() ? shell_work_h() : r.h);
            r = desk_win_rect(w);
        }
        if (r.x + r.w < 32)                 { r.x = 32 - r.w; }
        if (r.x > cw - 32)                  { r.x = cw - 32; }
        if (r.y > shell_work_h() - DESK_TITLE_H) { r.y = shell_work_h() - DESK_TITLE_H; }
        if (r.y < 0)                        { r.y = 0; }
        comp_layer_move(w->layer, r.x, r.y);
    }
}
