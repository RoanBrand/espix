/*
 * The LVGL driver for espix apps (lv_espix.h).
 *
 * LVGL draws in DIRECT mode into the screen's own buffer: the canvas itself on the S3,
 * a surface mapped into the app on the S31. The lock is held from the start of a render
 * to its end, and each area LVGL flushes is presented as it comes, so a viewer gets
 * exactly what changed. Input is fed to LVGL as it is polled, in event mode, as the
 * desktop's port does.
 */
#include <time.h>
#include <unistd.h>

#include "espix_gfx.h"
#include "lv_espix.h"

/* How far one wheel notch scrolls. */
#define WHEEL_STEP 48
/* The longest the loop sleeps, so input waits at most this long. */
#define IDLE_MAX_MS 10

/* RFB's button mask: left, and the wheel's two directions. */
#define BTN_LEFT       0x01
#define BTN_WHEEL_UP   0x08
#define BTN_WHEEL_DOWN 0x10

static struct {
    espix_gfx_t   *g;
    lv_display_t  *disp;
    lv_draw_buf_t  buf;
    bool           locked;

    lv_indev_t    *ptr;
    int32_t        px, py;
    uint8_t        buttons;
    lv_obj_t      *cursor;

    lv_indev_t    *kbd;
    uint32_t       key;
    bool           kdown;
} s;

static uint32_t tick_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000);
}

static void delay_ms(uint32_t ms)
{
    usleep(ms * 1000u);
}

static void lock(void)
{
    if (!s.locked) {
        (void)espix_gfx_lock(s.g);
        s.locked = true;
    }
}

static void unlock(void)
{
    if (s.locked) {
        espix_gfx_unlock(s.g);
        s.locked = false;
    }
}

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    LV_UNUSED(px);
    if (s.locked && lv_area_get_width(a) > 0 && lv_area_get_height(a) > 0) {
        espix_gfx_present_rect(s.g, a->x1, a->y1, lv_area_get_width(a), lv_area_get_height(a));
        (void)espix_gfx_lock(s.g);
    }
    lv_display_flush_ready(d);
}

static void render_start_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    lock();
}

static void render_ready_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    unlock();
}

static void delete_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    unlock();
    espix_gfx_close(s.g);
    s.g    = NULL;
    s.disp = NULL;
    s.ptr  = NULL;
    s.kbd  = NULL;
}

lv_display_t *lv_espix_display_create(int32_t w, int32_t h)
{
    if (s.g != NULL) {
        return NULL;
    }
    lv_tick_set_cb(tick_ms);
    lv_delay_set_cb(delay_ms);

    s.g = espix_gfx_open_mode((int)w, (int)h);
    if (s.g == NULL) {
        return NULL;
    }
    const espix_gfx_fb_t fb = espix_gfx_lock(s.g);
    espix_gfx_unlock(s.g);
    lv_display_t *d = (fb.pixels != NULL) ? lv_display_create(fb.w, fb.h) : NULL;
    if (d == NULL) {
        espix_gfx_close(s.g);
        s.g = NULL;
        return NULL;
    }
    const uint32_t stride = (uint32_t)fb.stride * sizeof(uint16_t);

    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_draw_buf_init(&s.buf, (uint32_t)fb.w, (uint32_t)fb.h, LV_COLOR_FORMAT_RGB565, stride,
                     fb.pixels, stride * (uint32_t)fb.h);
    lv_display_set_draw_buffers(d, &s.buf, NULL);
    lv_display_set_render_mode(d, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(d, flush_cb);
    lv_display_add_event_cb(d, render_start_cb, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(d, render_ready_cb, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(d, delete_cb, LV_EVENT_DELETE, NULL);
    s.disp = d;
    s.px   = fb.w / 2;
    s.py   = fb.h / 2;
    return d;
}

static void ptr_read(lv_indev_t *in, lv_indev_data_t *data)
{
    LV_UNUSED(in);
    data->point.x = s.px;
    data->point.y = s.py;
    data->state   = (s.buttons & BTN_LEFT) ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *lv_espix_pointer_create(lv_display_t *d)
{
    if (d == NULL || d != s.disp || s.ptr != NULL) {
        return NULL;
    }
    s.ptr = lv_indev_create();
    if (s.ptr == NULL) {
        return NULL;
    }
    lv_indev_set_type(s.ptr, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s.ptr, ptr_read);
    lv_indev_set_display(s.ptr, d);
    lv_indev_set_mode(s.ptr, LV_INDEV_MODE_EVENT);
    return s.ptr;
}

static void kbd_read(lv_indev_t *in, lv_indev_data_t *data)
{
    LV_UNUSED(in);
    data->key   = s.key;
    data->state = s.kdown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *lv_espix_keypad_create(lv_display_t *d)
{
    if (d == NULL || d != s.disp || s.kbd != NULL) {
        return NULL;
    }
    lv_group_t *g = lv_group_get_default();
    if (g == NULL && (g = lv_group_create()) != NULL) {
        lv_group_set_default(g);
    }
    s.kbd = lv_indev_create();
    if (s.kbd == NULL || g == NULL) {
        return NULL;
    }
    lv_indev_set_type(s.kbd, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(s.kbd, kbd_read);
    lv_indev_set_display(s.kbd, d);
    lv_indev_set_mode(s.kbd, LV_INDEV_MODE_EVENT);
    lv_indev_set_group(s.kbd, g);
    return s.kbd;
}

/* The topmost object under (x, y), popups first. */
static lv_obj_t *obj_at(int32_t x, int32_t y)
{
    lv_point_t pt = { x, y };
    lv_obj_t  *o  = lv_indev_search_obj(lv_display_get_layer_top(s.disp), &pt);

    return (o != NULL) ? o : lv_indev_search_obj(lv_display_get_screen_active(s.disp), &pt);
}

static void wheel(int notches)
{
    for (lv_obj_t *o = obj_at(s.px, s.py); o != NULL; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_scrollable(o) && (lv_obj_get_scroll_dir(o) & LV_DIR_VER)
            && lv_obj_get_scroll_top(o) + lv_obj_get_scroll_bottom(o) > 0) {
            lv_obj_scroll_by_bounded(o, 0, notches * WHEEL_STEP, LV_ANIM_OFF);
            return;
        }
    }
}

static void pointer(int32_t x, int32_t y, uint8_t buttons)
{
    const int32_t w = lv_display_get_horizontal_resolution(s.disp);
    const int32_t h = lv_display_get_vertical_resolution(s.disp);
    const uint8_t pressed = buttons & (uint8_t)~s.buttons;

    s.px      = LV_CLAMP(0, x, w - 1);
    s.py      = LV_CLAMP(0, y, h - 1);
    s.buttons = buttons;
    if (s.ptr != NULL) {
        lv_indev_read(s.ptr);
    }
    if (pressed & BTN_WHEEL_UP) {
        wheel(1);
    }
    if (pressed & BTN_WHEEL_DOWN) {
        wheel(-1);
    }
}

/* A local mouse moves a pointer only the screen shows, so it gets a cursor; a viewer draws its own. */
static void show_cursor(void)
{
    if (s.cursor != NULL || s.ptr == NULL) {
        return;
    }
    s.cursor = lv_obj_create(lv_layer_sys());
    lv_obj_remove_style_all(s.cursor);
    lv_obj_set_size(s.cursor, 10, 10);
    lv_obj_set_style_radius(s.cursor, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s.cursor, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s.cursor, lv_color_white(), 0);
    lv_obj_set_style_border_width(s.cursor, 2, 0);
    lv_obj_set_style_border_color(s.cursor, lv_color_black(), 0);
    lv_indev_set_cursor(s.ptr, s.cursor);
}

static uint32_t lv_key(uint32_t keysym)
{
    switch (keysym) {
    case 0xFF52: return LV_KEY_UP;
    case 0xFF54: return LV_KEY_DOWN;
    case 0xFF51: return LV_KEY_LEFT;
    case 0xFF53: return LV_KEY_RIGHT;
    case 0xFF1B: return LV_KEY_ESC;
    case 0xFFFF:
    case 0xFF9F: return LV_KEY_DEL;
    case 0xFF08: return LV_KEY_BACKSPACE;
    case 0xFF0D:
    case 0xFF8D: return LV_KEY_ENTER;
    case 0xFF09: return LV_KEY_NEXT;
    case 0xFE20: return LV_KEY_PREV;            /* ISO_Left_Tab: Shift+Tab */
    case 0xFF50: return LV_KEY_HOME;
    case 0xFF57: return LV_KEY_END;
    default:
        break;
    }
    return (keysym >= 0x20 && keysym <= 0x7E) ? keysym : 0;
}

static void key(uint32_t keysym, bool down)
{
    const uint32_t k = lv_key(keysym);

    if (k == 0 || s.kbd == NULL) {
        return;
    }
    s.key   = k;
    s.kdown = down;
    lv_indev_read(s.kbd);
}

static void input(void)
{
    espix_input_event_t ev;

    while (s.g != NULL && espix_gfx_poll_event(s.g, &ev)) {
        switch (ev.kind) {
        case ESPIX_INPUT_POINTER:
            pointer(ev.x, ev.y, ev.buttons);
            break;
        case ESPIX_INPUT_MOTION:
            show_cursor();
            pointer(s.px + ev.x, s.py + ev.y, s.buttons);
            break;
        case ESPIX_INPUT_KEY:
            key(ev.keysym, ev.down);
            break;
        }
    }
}

void lv_espix_run(const volatile sig_atomic_t *stop)
{
    while (s.g != NULL && (stop == NULL || !*stop)) {
        input();
        uint32_t next = lv_timer_handler();
        if (next > IDLE_MAX_MS) {
            next = IDLE_MAX_MS;
        }
        if (next > 0) {
            usleep(next * 1000u);
        }
    }
}
