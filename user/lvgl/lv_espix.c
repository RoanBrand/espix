/*
 * The LVGL driver for espix apps (lv_espix.h).
 *
 * Two ways to draw, chosen per chip and overridden with LV_ESPIX_BAND (rows; 0 is direct):
 *
 * - In a band (the S3): LVGL draws a band of rows in the app's own memory, and each band
 *   is copied into the screen under its lock and presented. The lock is held for a copy,
 *   not a render, so the VNC encoder works while LVGL draws.
 * - Direct (the S31): LVGL draws in the screen's buffer itself, which on the S31 is a
 *   surface of the app's own that present copies in. The loop holds the lock while LVGL
 *   runs, so a render never meets a resize, and a render's areas are presented together.
 *
 * Under a desktop "the screen" is a window's content (espix_gfx_open_window()), drawn the
 * same way: the lock gives its buffer, and the desktop composites what was presented.
 *
 * Keys are fed to LVGL as they arrive; the pointer is queued for LVGL's own reads (pointer()).
 *
 * Between LVGL's timers the loop sleeps in poll() on the window's events. LVGL stops its refresh
 * and animation timers while nothing changes, and the pointer's stops here, so an idle app is
 * woken by input alone.
 *
 * Paced with LV_ESPIX_PACE=1: LVGL keeps one frame ahead of what the kernel has taken
 * (ESPIX_INPUT_FRAME) and no more. One ahead, not none: a frame drawn only once the last was
 * taken arrives a render late for the viewer's next request. Only once a FRAME has been seen,
 * and never longer than PACE_GIVE_UP_MS. Off by default: it saved no CPU on either chip, and on
 * the S3 a viewer got fewer updates with it.
 */
#define _GNU_SOURCE     /* pipe2() */
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "espix_gfx.h"
#include "lv_espix.h"
#if LV_USE_PERF_MONITOR
#include "display/lv_display_private.h"
#endif

/* How far one wheel notch scrolls. */
#define WHEEL_STEP 48
/* The longest the loop sleeps: a stop asked for just before it does is seen this late at worst. */
#define IDLE_MAX_MS 1000
/* And when there is no descriptor to be woken by. */
#define BLIND_MAX_MS 10

#ifdef ESPIX_NOMMU_APP
#define BAND_ROWS 100               /* the S3: the app draws in the canvas itself otherwise */
#else
#define BAND_ROWS 0                 /* the S31: the screen is a surface of the app's own */
#endif

#define PACE_GIVE_UP_MS 250

/* Pointer states held for LVGL's next read. */
#define PQ_LEN 64

/* RFB's button mask: left, and the wheel's two directions. */
#define BTN_LEFT       0x01
#define BTN_WHEEL_UP   0x08
#define BTN_WHEEL_DOWN 0x10

static struct {
    espix_gfx_t   *g;
    lv_display_t  *disp;
    lv_draw_buf_t  buf;
    bool           locked;
    lv_area_t      dirty;           /* this render's flushed areas, joined */
    bool           any;
    uint8_t       *band;            /* NULL: direct */
    int32_t        band_w, band_rows;
    bool           resized;         /* the screen changed size under a band; applied between renders */

    lv_indev_t    *ptr;
    int32_t        px, py;          /* what LVGL last read */
    bool           down;
    int32_t        qx, qy;          /* the newest input, as queued */
    uint8_t        buttons;
    struct { int16_t x, y; bool down; } pq[PQ_LEN];
    int            pq_head, pq_n;
    lv_obj_t      *cursor;

    lv_indev_t    *kbd;
    uint32_t       key;
    bool           kdown;

    bool           closed;          /* the window's close button, or another app took the screen */

    pthread_t      loop;            /* the thread in lv_espix_run() */
    int            wake[2];         /* a pipe another thread wakes it by */
    bool           woken;           /* and has written to */

    bool           paced;           /* the kernel sends FRAME */
    bool           pace_off;        /* not LV_ESPIX_PACE=1 */
    int            ahead;           /* frames presented since the last FRAME */
    bool           owed;            /* two ahead: rendering waits */
    uint32_t       owed_ms;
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

/* Point LVGL's buffer at the screen's pixels, at their size. */
static void bind(const espix_gfx_fb_t *fb)
{
    const uint32_t stride = (uint32_t)fb->stride * sizeof(uint16_t);

    if (fb->w != lv_display_get_horizontal_resolution(s.disp)
        || fb->h != lv_display_get_vertical_resolution(s.disp)) {
        lv_display_set_resolution(s.disp, fb->w, fb->h);
    }
    lv_draw_buf_init(&s.buf, (uint32_t)fb->w, (uint32_t)fb->h, LV_COLOR_FORMAT_RGB565, stride,
                     fb->pixels, stride * (uint32_t)fb->h);
    lv_display_set_draw_buffers(s.disp, &s.buf, NULL);
}

/* The screen, locked, with LVGL's buffer on it: a resize between locks moves the pixels. */
static void lock(void)
{
    if (s.locked || s.g == NULL) {
        return;
    }
    const espix_gfx_fb_t fb = espix_gfx_lock(s.g);

    s.locked = true;
    if (fb.pixels != NULL && ((void *)fb.pixels != s.buf.data || fb.w != (int)s.buf.header.w
                              || fb.h != (int)s.buf.header.h)) {
        bind(&fb);
    }
}

/* A frame presented: with two ahead of what was taken, rendering waits for a FRAME. */
static void frame_presented(void)
{
    if (s.paced && !s.pace_off && s.disp != NULL && ++s.ahead >= 2) {
        s.owed    = true;
        s.owed_ms = tick_ms();
        lv_timer_pause(lv_display_get_refr_timer(s.disp));
    }
}

static void frame_taken(void)
{
    s.paced = true;
    s.ahead = 0;
    if (s.owed) {
        lv_timer_t *refr = lv_display_get_refr_timer(s.disp);
        s.owed = false;
        lv_timer_resume(refr);
        lv_timer_ready(refr);       /* now, not at the refresh period's next tick */
    }
}

/* Present what this render flushed, which also unlocks; or just unlock. */
static void unlock(void)
{
    if (!s.locked) {
        return;
    }
    s.locked = false;
    if (s.any) {
        s.any = false;
        espix_gfx_present_rect(s.g, s.dirty.x1, s.dirty.y1, lv_area_get_width(&s.dirty),
                               lv_area_get_height(&s.dirty));
        frame_presented();
    } else {
        espix_gfx_unlock(s.g);
    }
}

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    LV_UNUSED(px);
    if (s.locked && lv_area_get_width(a) > 0 && lv_area_get_height(a) > 0) {
        if (s.any) {
            s.dirty.x1 = LV_MIN(s.dirty.x1, a->x1);
            s.dirty.y1 = LV_MIN(s.dirty.y1, a->y1);
            s.dirty.x2 = LV_MAX(s.dirty.x2, a->x2);
            s.dirty.y2 = LV_MAX(s.dirty.y2, a->y2);
        } else {
            s.dirty = *a;
            s.any   = true;
        }
    }
    lv_display_flush_ready(d);
}

/* A band LVGL finished: copied into the screen under its lock, and presented. */
static void flush_band_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    const espix_gfx_fb_t fb = espix_gfx_lock(s.g);
    const int32_t        w  = lv_area_get_width(a);
    const int32_t        h  = lv_area_get_height(a);

    if (fb.pixels != NULL && fb.w == lv_display_get_horizontal_resolution(d)
        && fb.h == lv_display_get_vertical_resolution(d)) {
        for (int32_t y = 0; y < h; y++) {
            memcpy(fb.pixels + (size_t)(a->y1 + y) * fb.stride + a->x1, px + (size_t)y * w * 2,
                   (size_t)w * 2);
        }
        espix_gfx_present_rect(s.g, a->x1, a->y1, w, h);
        if (lv_display_flush_is_last(d)) {
            frame_presented();
        }
    } else {
        s.resized = fb.pixels != NULL;
        espix_gfx_unlock(s.g);
    }
    lv_display_flush_ready(d);
}

/* The band's display takes the screen's new size; a wider screen needs a wider band. */
static void band_resize(void)
{
    const espix_gfx_fb_t fb = espix_gfx_lock(s.g);
    espix_gfx_unlock(s.g);
    s.resized = false;
    if (fb.pixels == NULL) {
        return;
    }
    if (fb.w > s.band_w) {
        uint8_t *band = malloc((size_t)fb.w * s.band_rows * 2);
        if (band == NULL) {
            return;
        }
        lv_display_set_buffers(s.disp, band, NULL, (uint32_t)fb.w * s.band_rows * 2,
                               LV_DISPLAY_RENDER_MODE_PARTIAL);
        free(s.band);
        s.band   = band;
        s.band_w = fb.w;
    }
    lv_display_set_resolution(s.disp, fb.w, fb.h);
}

/* The loop already holds the lock; this is for a render outside lv_espix_run(). */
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

#if LV_USE_PERF_MONITOR
/* LVGL built with its monitor never stops the refresh timer, to count frames: stopped here, where LVGL does without. */
static void refr_start_cb(lv_event_t *e)
{
    lv_display_t *const d = lv_event_get_target(e);

    if (d->perf_sysmon_backend.timer == NULL || lv_timer_get_paused(d->perf_sysmon_backend.timer)) {
        lv_timer_pause(lv_display_get_refr_timer(d));
    }
}
#endif

static void delete_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    unlock();
    espix_gfx_close(s.g);
    free(s.band);
    s.band = NULL;
    s.g    = NULL;
    s.disp = NULL;
    s.ptr  = NULL;
    s.kbd  = NULL;
}

lv_display_t *lv_espix_display_create(int32_t w, int32_t h)
{
    return lv_espix_window_create(NULL, w, h, 0);
}

void lv_espix_window_size_hints(int32_t min_w, int32_t min_h, int32_t max_w, int32_t max_h)
{
    espix_gfx_size_hints(s.g, (int)min_w, (int)min_h, (int)max_w, (int)max_h);
}

#if LV_USE_LOG && !LV_LOG_PRINTF
/* LVGL's log through the app's stdio, where the library cannot reach it (the S3's liblvgl.so). */
static void log_cb(lv_log_level_t level, const char *buf)
{
    (void)level;
    fputs(buf, stderr);
}
#endif

lv_display_t *lv_espix_window_create(const char *title, int32_t w, int32_t h, uint32_t flags)
{
    if (s.g != NULL) {
        return NULL;
    }
    lv_tick_set_cb(tick_ms);
    lv_delay_set_cb(delay_ms);
#if LV_USE_LOG && !LV_LOG_PRINTF
    lv_log_register_print_cb(log_cb);
#endif

    const char *pace = getenv("LV_ESPIX_PACE");
    s.pace_off = pace == NULL || strcmp(pace, "1") != 0;
    s.paced    = false;
    s.owed     = false;
    s.ahead    = 0;

    s.g = espix_gfx_open_window(title, (int)w, (int)h, flags);
    if (s.g == NULL) {
        return NULL;
    }
    const espix_gfx_fb_t fb = espix_gfx_lock(s.g);
    lv_display_t *d = (fb.pixels != NULL) ? lv_display_create(fb.w, fb.h) : NULL;
    if (d == NULL) {
        espix_gfx_unlock(s.g);
        espix_gfx_close(s.g);
        s.g = NULL;
        return NULL;
    }
    s.disp = d;
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
#if LV_USE_PERF_MONITOR && defined(LV_ESPIX_PERF_HIDDEN)
    /* lv_sysmon_performance_resume() measures, and lv_sysmon_show_performance() shows it. */
    lv_sysmon_hide_performance(d);
    lv_sysmon_performance_pause(d);
#endif

    const char *env  = getenv("LV_ESPIX_BAND");
    const int   rows = (env != NULL) ? atoi(env) : BAND_ROWS;

    s.band = (rows > 0) ? malloc((size_t)fb.w * rows * 2) : NULL;
    if (s.band != NULL) {
        espix_gfx_unlock(s.g);
        s.band_w    = fb.w;
        s.band_rows = (rows < fb.h) ? rows : fb.h;
        lv_display_set_buffers(d, s.band, NULL, (uint32_t)fb.w * s.band_rows * 2,
                               LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_display_set_flush_cb(d, flush_band_cb);
    } else {
        bind(&fb);
        espix_gfx_unlock(s.g);
        lv_display_set_render_mode(d, LV_DISPLAY_RENDER_MODE_DIRECT);
        lv_display_set_flush_cb(d, flush_cb);
        lv_display_add_event_cb(d, render_start_cb, LV_EVENT_RENDER_START, NULL);
        lv_display_add_event_cb(d, render_ready_cb, LV_EVENT_RENDER_READY, NULL);
    }
#if LV_USE_PERF_MONITOR
    lv_display_add_event_cb(d, refr_start_cb, LV_EVENT_REFR_START, NULL);
#endif
    lv_display_add_event_cb(d, delete_cb, LV_EVENT_DELETE, NULL);
    s.px   = s.qx = fb.w / 2;
    s.py   = s.qy = fb.h / 2;
    return d;
}

static void ptr_read(lv_indev_t *in, lv_indev_data_t *data)
{
    if (s.pq_n > 0) {
        int i = s.pq_head;

        s.pq_head = (s.pq_head + 1) % PQ_LEN;
        s.pq_n--;
        /* A press or release is a read of its own; a move runs on to the next button change. */
        if (s.pq[i].down == s.down) {
            while (s.pq_n > 0 && s.pq[s.pq_head].down == s.down) {
                i         = s.pq_head;
                s.pq_head = (s.pq_head + 1) % PQ_LEN;
                s.pq_n--;
            }
        }
        s.px   = s.pq[i].x;
        s.py   = s.pq[i].y;
        s.down = s.pq[i].down;
    }
    data->point.x          = s.px;
    data->point.y          = s.py;
    data->state            = s.down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = s.pq_n > 0;
    /* Read again when something comes: only a pressed pointer has more to say by standing still. */
    if (s.pq_n == 0 && !s.down) {
        lv_timer_pause(lv_indev_get_read_timer(in));
    }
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
    for (lv_obj_t *o = obj_at(s.qx, s.qy); o != NULL; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_scrollable(o) && (lv_obj_get_scroll_dir(o) & LV_DIR_VER)
            && lv_obj_get_scroll_top(o) + lv_obj_get_scroll_bottom(o) > 0) {
            lv_obj_scroll_by_bounded(o, 0, notches * WHEEL_STEP, LV_ANIM_OFF);
            return;
        }
    }
}

/*
 * Queued for LVGL's own read, as a polled mouse is: fed one event at a time, LVGL's timer
 * reads in between would see the pointer stand still, and a swipe never adds up to a gesture.
 */
static void pq_push(int32_t x, int32_t y, bool down)
{
    if (s.pq_n == PQ_LEN) {
        s.pq_head = (s.pq_head + 1) % PQ_LEN;
        s.pq_n--;
    }
    const int i = (s.pq_head + s.pq_n++) % PQ_LEN;

    s.pq[i].x    = (int16_t)x;
    s.pq[i].y    = (int16_t)y;
    s.pq[i].down = down;
    if (s.ptr != NULL) {
        lv_timer_resume(lv_indev_get_read_timer(s.ptr));
    }
}

static void pointer(int32_t x, int32_t y, uint8_t buttons)
{
    const int32_t w = lv_display_get_horizontal_resolution(s.disp);
    const int32_t h = lv_display_get_vertical_resolution(s.disp);
    const uint8_t pressed = buttons & (uint8_t)~s.buttons;

    s.qx      = LV_CLAMP(0, x, w - 1);
    s.qy      = LV_CLAMP(0, y, h - 1);
    s.buttons = buttons;
    pq_push(s.qx, s.qy, (buttons & BTN_LEFT) != 0);
    if (pressed & BTN_WHEEL_UP) {
        wheel(1);
    }
    if (pressed & BTN_WHEEL_DOWN) {
        wheel(-1);
    }
}

/* The desktop's arrow, 12x19 (compositor.c): white, ringed in black, a pixel larger all round. */
#define CUR_W  12
#define CUR_H  19
#define CUR_BW (CUR_W + 2)
#define CUR_BH (CUR_H + 2)

static const uint16_t s_arrow[CUR_H] = {
    0x800, 0xC00, 0xA00, 0x900, 0x880, 0x840, 0x820, 0x810, 0x808, 0x804,
    0x83E, 0x920, 0xA90, 0xC90, 0x848, 0x048, 0x024, 0x024, 0x018,
};

static uint32_t      s_cur_px[CUR_BW * CUR_BH];
static lv_image_dsc_t s_cur_img;

static bool arrow_bit(int bx, int by)
{
    const int ax = bx - 1, ay = by - 1;

    return ax >= 0 && ax < CUR_W && ay >= 0 && ay < CUR_H && (s_arrow[ay] & (1u << (CUR_W - 1 - ax)));
}

static void cursor_build(void)
{
    for (int by = 0; by < CUR_BH; by++) {
        for (int bx = 0; bx < CUR_BW; bx++) {
            bool edge = false;

            for (int dy = -1; dy <= 1 && !edge; dy++) {
                for (int dx = -1; dx <= 1 && !edge; dx++) {
                    edge = arrow_bit(bx + dx, by + dy);
                }
            }
            s_cur_px[by * CUR_BW + bx] = arrow_bit(bx, by) ? 0xFFFFFFFFu : edge ? 0xFF000000u : 0;
        }
    }
    s_cur_img.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_cur_img.header.cf     = LV_COLOR_FORMAT_ARGB8888;
    s_cur_img.header.w      = CUR_BW;
    s_cur_img.header.h      = CUR_BH;
    s_cur_img.header.stride = CUR_BW * 4;
    s_cur_img.data_size     = sizeof(s_cur_px);
    s_cur_img.data          = (const uint8_t *)s_cur_px;
}

/* Shown once a mouse is seen -- a viewer's or a local one -- as the desktop shows its own; a touch screen never sends one. */
static void show_cursor(void)
{
    if (s.cursor != NULL || s.ptr == NULL || espix_gfx_is_window(s.g)) {
        return;
    }
    cursor_build();
    s.cursor = lv_image_create(lv_layer_sys());
    lv_image_set_src(s.cursor, &s_cur_img);
    lv_obj_set_clickable(s.cursor, false);
    lv_obj_set_style_translate_x(s.cursor, -1, 0);
    lv_obj_set_style_translate_y(s.cursor, -1, 0);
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
            show_cursor();
            pointer(ev.x, ev.y, ev.buttons);
            break;
        case ESPIX_INPUT_MOTION:
            show_cursor();
            pointer(s.qx + ev.x, s.qy + ev.y, s.buttons);
            break;
        case ESPIX_INPUT_KEY:
            key(ev.keysym, ev.down);
            break;
        case ESPIX_INPUT_CLOSE:
            s.closed = true;
            break;
        case ESPIX_INPUT_RESIZE:
            /* Direct drawing rebinds at its next lock; a band is resized between renders. */
            s.resized = s.band != NULL;
            break;
        case ESPIX_INPUT_FRAME:
            frame_taken();
            break;
        case ESPIX_INPUT_LEAVE:
            pq_push(-1, -1, false);     /* off the display: nothing stays hovered */
            break;
        case ESPIX_INPUT_FOCUS:
            break;
        }
    }
}

#if LV_USE_OS != LV_OS_NONE
/* A timer was made or resumed: by another thread, with lv_lock(), while the loop sleeps until the ones it knew of. */
static void timers_changed(void *arg)
{
    LV_UNUSED(arg);
    if (!pthread_equal(pthread_self(), s.loop) && !__atomic_load_n(&s.woken, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&s.woken, true, __ATOMIC_SEQ_CST);
        (void)!write(s.wake[1], "", 1);
    }
}

static bool wake_open(void)
{
    s.loop  = pthread_self();
    s.woken = false;
    if (pipe2(s.wake, O_NONBLOCK | O_CLOEXEC) != 0) {
        s.wake[0] = -1;
        return false;
    }
    lv_timer_handler_set_resume_cb(timers_changed, NULL);
    return true;
}

static void wake_close(void)
{
    if (s.wake[0] >= 0) {
        lv_lock();
        lv_timer_handler_set_resume_cb(NULL, NULL);
        lv_unlock();
        close(s.wake[0]);
        close(s.wake[1]);
    }
}
#else
static bool wake_open(void)
{
    s.wake[0] = -1;
    return true;
}

static void wake_close(void) { }
#endif

/* Until input, another thread's wake, a signal, or ms. */
static void idle(uint32_t ms)
{
    struct pollfd p[2] = {
        { .fd = espix_gfx_event_fd(s.g), .events = POLLIN }, { .fd = s.wake[0], .events = POLLIN },
    };

    if (p[0].fd < 0) {
        ms = LV_MIN(ms, BLIND_MAX_MS);
    }
    if (s.owed) {
        ms = LV_MIN(ms, PACE_GIVE_UP_MS);
    }
    if (poll(p, 2, (int)ms) <= 0) {
        return;
    }
    if ((p[0].revents & (POLLIN | POLLHUP)) == POLLHUP) {
        s.closed = true;
    }
    if (p[1].revents != 0) {
        char b[8];
        while (read(s.wake[0], b, sizeof(b)) > 0) {
        }
        __atomic_store_n(&s.woken, false, __ATOMIC_SEQ_CST);     /* after the read: from here on a change is seen by the next turn */
    }
}

static bool done(const volatile sig_atomic_t *stop)
{
    return s.g == NULL || s.closed || (stop != NULL && *stop);
}

void lv_espix_run(const volatile sig_atomic_t *stop)
{
    const uint32_t max = wake_open() ? IDLE_MAX_MS : BLIND_MAX_MS;

    s.closed = false;
    while (!done(stop)) {
        /* Around the screen's lock too, so a thread that renders with lv_lock() takes the two in the same order. */
        lv_lock();
        input();
        if (s.owed && tick_ms() - s.owed_ms > PACE_GIVE_UP_MS) {
            frame_taken();
        }
        if (s.band == NULL) {
            lock();
        } else if (s.resized) {
            band_resize();
        }
        const uint32_t next = lv_timer_handler();
        unlock();
        lv_unlock();
        if (next > 0 && !done(stop)) {
            idle(LV_MIN(next, max));
        }
    }
    wake_close();
}
