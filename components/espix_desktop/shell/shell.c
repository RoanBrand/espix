/*
 * The shell: what the desktop is when no app is open -- the background and its icons, the
 * taskbar, the start menu -- and the small layer helper they share.
 */

#include "desk.h"

#define TICK_MS 5000

static lv_timer_t *s_tick;

/* ------------------------------------------------------------------ */
/* Layers drawn by LVGL                                                */
/* ------------------------------------------------------------------ */

static void layer_drawn(void *ctx, espix_rect_t r)
{
    shell_layer_t *s = ctx;

    if (s->layer == NULL) {
        return;
    }
    if (!s->mapped) {
        if (!lv_display_flush_is_last(s->disp)) {
            return;
        }
        s->mapped = true;
        comp_layer_show(s->layer, s->visible);
        return;
    }
    comp_layer_damage(s->layer, r);
}

bool shell_layer_init(shell_layer_t *s, desk_band_t band, int x, int y, int w, int h)
{
    *s = (shell_layer_t){ .visible = true };
    s->surf = espix_surface_new(w, h);
    if (s->surf == NULL) {
        return false;
    }
    s->disp = espix_lv_display_new(s->surf, layer_drawn, s);
    if (s->disp == NULL) {
        shell_layer_free(s);
        return false;
    }
    theme_apply(s->disp);
    s->layer = comp_layer_new(band, x, y, s->surf, s->disp);
    if (s->layer == NULL) {
        shell_layer_free(s);
        return false;
    }
    return true;
}

void shell_layer_free(shell_layer_t *s)
{
    if (s->layer != NULL) {
        comp_layer_free(s->layer);
    }
    if (s->disp != NULL) {
        espix_lv_display_delete(s->disp);
    }
    espix_surface_free(s->surf);
    *s = (shell_layer_t){ 0 };
}

void shell_layer_show(shell_layer_t *s, bool on)
{
    s->visible = on;
    if (s->layer != NULL && s->mapped) {
        comp_layer_show(s->layer, on);
    }
}

bool shell_layer_resize(shell_layer_t *s, int x, int y, int w, int h)
{
    if (s->layer == NULL) {
        return false;
    }
    const espix_rect_t was = comp_layer_rect(s->layer);

    if (was.w == w && was.h == h) {
        comp_layer_move(s->layer, x, y);
        return true;
    }
    espix_surface_t *n = espix_surface_new(w, h);
    if (n == NULL) {
        return false;
    }
    espix_surface_t *old = s->surf;

    espix_lv_display_set_surface(s->disp, n);
    s->surf = n;
    lv_refr_now(s->disp);
    comp_layer_set_surface(s->layer, n, x, y);
    espix_surface_free(old);
    return true;
}

lv_obj_t *shell_layer_screen(shell_layer_t *s)
{
    return lv_display_get_screen_active(s->disp);
}

espix_rect_t shell_obj_rect(shell_layer_t *s, lv_obj_t *o)
{
    const espix_rect_t l = comp_layer_rect(s->layer);
    lv_area_t          a;

    lv_obj_update_layout(o);
    lv_obj_get_coords(o, &a);
    return (espix_rect_t){ l.x + a.x1, l.y + a.y1, lv_area_get_width(&a), lv_area_get_height(&a) };
}

/* ------------------------------------------------------------------ */
/* The whole of it                                                     */
/* ------------------------------------------------------------------ */

int shell_work_h(void)
{
    return desk_canvas_h() - DESK_PANEL_H;
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    shell_tick();
}

bool shell_start(void)
{
    if (!background_start() || !panel_start() || !menu_start()) {
        return false;
    }
    s_tick = lv_timer_create(tick_cb, TICK_MS, NULL);
    return true;
}

void shell_stop(void)
{
    if (s_tick != NULL) {
        lv_timer_delete(s_tick);
        s_tick = NULL;
    }
    dialog_stop();
    menu_stop();
    panel_stop();
    background_stop();
}

void shell_resized(void)
{
    background_resized();
    panel_resized();
    menu_resized();
}

void shell_tick(void)
{
    panel_tick();
    background_tick();
}

size_t shell_describe(char *out, size_t len)
{
    size_t n = panel_describe(out, len);

    if (n < len) {
        n += menu_describe(out + n, len - n);
    }
    if (n < len) {
        n += background_describe(out + n, len - n);
    }
    return n;
}
