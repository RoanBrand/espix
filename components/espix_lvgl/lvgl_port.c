/*
 * The LVGL port: surfaces as displays, input fed as events, a tick from the system clock.
 *
 * No task and no lock here. The desktop's task is the one that calls LVGL; every other task
 * posts to it. LVGL's own drawing threads only render the tasks a refresh hands them, and
 * the refresh waits for them, so nothing here runs beside them.
 */

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"

#include "espix_lvgl.h"
#include "lvgl_port_priv.h"

/* Rows of a scrollbar's track a press counts as on it, for a mouse rather than a finger. */
#define SCROLLBAR_GRAB_W 12

/* How far one wheel notch scrolls. */
#define WHEEL_STEP 48

#if LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM

/* Widgets in PSRAM, internal only when PSRAM is out: plain malloc puts small blocks internal. */
void lv_mem_init(void)
{
}

void lv_mem_deinit(void)
{
}

void *lv_malloc_core(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    return (p != NULL) ? p : heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void *lv_realloc_core(void *p, size_t size)
{
    if (size == 0) {
        heap_caps_free(p);
        return NULL;
    }
    void *q = heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    return (q != NULL) ? q : heap_caps_realloc(p, size, MALLOC_CAP_8BIT);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon)
{
    multi_heap_info_t info;

    heap_caps_get_info(&info, MALLOC_CAP_SPIRAM);
    mon->total_size  = info.total_free_bytes + info.total_allocated_bytes;
    mon->free_size   = info.total_free_bytes;
    mon->free_biggest_size = info.largest_free_block;
    mon->max_used    = mon->total_size - info.minimum_free_bytes;
    mon->used_pct    = (mon->total_size > 0)
                       ? (uint8_t)(100 - (100 * mon->free_size) / mon->total_size) : 0;
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}

#endif

static uint32_t tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void espix_lvgl_init(void)
{
    if (lv_is_initialized()) {
        return;
    }
    lv_init();
    lv_tick_set_cb(tick_ms);
#if SOC_PPA_SUPPORTED
    espix_lv_draw_ppa_init();
#endif
}

/* The id LVGL gave the wheel event; LVGL's ids start again after lv_deinit(). */
static uint32_t s_wheel_id;

void espix_lvgl_deinit(void)
{
    if (!lv_is_initialized()) {
        return;
    }
    (void)espix_lv_partial_set(0);
    s_wheel_id = 0;
    lv_deinit();
}

#if !SOC_PPA_SUPPORTED
void espix_lv_accel_set(bool on)
{
    (void)on;
}

bool espix_lv_accel(void)
{
    return false;
}
#endif

uint32_t espix_lvgl_run(void)
{
    return lv_timer_handler();
}

/* A display's own state: its surface, who hears about damage, and its input. */
typedef struct port_disp {
    struct port_disp  *next;
    lv_display_t      *disp;
    espix_surface_t   *surf;
    espix_lv_damage_fn fn;
    void              *ctx;

    lv_indev_t *ptr;
    int16_t     px, py;
    bool        pdown;

    lv_obj_t   *sb;             /* the object whose scrollbar the pointer holds */
    int         sb_grab;        /* where on the thumb it was taken */

    lv_indev_t *kbd;
    lv_group_t *group;
    uint32_t    key;
    bool        kdown;
} port_disp_t;

static port_disp_t *s_disps;

/* Partial mode's one buffer, shared: displays render one at a time. NULL: direct mode. */
static uint8_t *s_part;
static size_t   s_part_size;

static port_disp_t *port(lv_display_t *d)
{
    return (d != NULL) ? lv_display_get_driver_data(d) : NULL;
}

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    port_disp_t *p = port(d);

    if (p != NULL && s_part != NULL) {
        const int   aw  = lv_area_get_width(a);
        const int   sw  = espix_surface_width(p->surf);
        espix_px_t *dst = espix_surface_pixels(p->surf) + (size_t)a->y1 * sw + a->x1;

        for (int y = 0; y < lv_area_get_height(a); y++) {
            memcpy(dst + (size_t)y * sw, px + (size_t)y * aw * sizeof(espix_px_t), (size_t)aw * sizeof(espix_px_t));
        }
    }
    if (p != NULL && p->fn != NULL) {
        p->fn(p->ctx, (espix_rect_t){ a->x1, a->y1, a->x2 - a->x1 + 1, a->y2 - a->y1 + 1 });
    }
    lv_display_flush_ready(d);
}

static void bind_surface(lv_display_t *d, espix_surface_t *s)
{
    const int w = espix_surface_width(s);
    const int h = espix_surface_height(s);

    lv_display_set_resolution(d, w, h);
    if (s_part != NULL) {
        lv_display_set_buffers(d, s_part, NULL, (uint32_t)s_part_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
        return;
    }
    lv_display_set_buffers(d, espix_surface_pixels(s), NULL,
                           (uint32_t)w * (uint32_t)h * sizeof(espix_px_t),
                           LV_DISPLAY_RENDER_MODE_DIRECT);
}

bool espix_lv_partial_set(size_t bytes)
{
    uint8_t *buf = NULL;

    if (bytes > 0) {
        buf = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            return false;
        }
    }
    uint8_t *old = s_part;

    s_part      = buf;
    s_part_size = bytes;
    for (port_disp_t *p = s_disps; p != NULL; p = p->next) {
        bind_surface(p->disp, p->surf);
        lv_obj_invalidate(lv_display_get_screen_active(p->disp));
    }
    heap_caps_free(old);
    return true;
}

lv_display_t *espix_lv_display_new(espix_surface_t *s, espix_lv_damage_fn fn, void *ctx)
{
    if (s == NULL) {
        return NULL;
    }
    port_disp_t *p = lv_malloc_zeroed(sizeof(*p));
    if (p == NULL) {
        return NULL;
    }
    lv_display_t *d = lv_display_create(espix_surface_width(s), espix_surface_height(s));
    if (d == NULL) {
        lv_free(p);
        return NULL;
    }
    p->disp = d;
    p->surf = s;
    p->fn   = fn;
    p->ctx  = ctx;
    p->next = s_disps;
    s_disps = p;
    lv_display_set_driver_data(d, p);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    bind_surface(d, s);
    lv_display_set_flush_cb(d, flush_cb);
    return d;
}

void espix_lv_display_set_surface(lv_display_t *d, espix_surface_t *s)
{
    port_disp_t *p = port(d);

    if (p == NULL || s == NULL) {
        return;
    }
    p->surf = s;
    bind_surface(d, s);
    lv_obj_invalidate(lv_display_get_screen_active(d));
}

void espix_lv_display_delete(lv_display_t *d)
{
    port_disp_t *p = port(d);

    if (d == NULL) {
        return;
    }
    if (p != NULL) {
        for (port_disp_t **pp = &s_disps; *pp != NULL; pp = &(*pp)->next) {
            if (*pp == p) {
                *pp = p->next;
                break;
            }
        }
        if (p->ptr != NULL) {
            lv_indev_delete(p->ptr);
        }
        if (p->kbd != NULL) {
            lv_indev_delete(p->kbd);
        }
        if (p->group != NULL) {
            lv_group_delete(p->group);
        }
    }
    lv_display_set_driver_data(d, NULL);
    lv_display_delete(d);
    lv_free(p);
}

static void ptr_read(lv_indev_t *in, lv_indev_data_t *data)
{
    port_disp_t *p = lv_indev_get_user_data(in);

    data->point.x = p->px;
    data->point.y = p->py;
    data->state   = p->pdown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *espix_lv_pointer(lv_display_t *d)
{
    port_disp_t *p = port(d);

    if (p == NULL) {
        return NULL;
    }
    if (p->ptr == NULL) {
        p->ptr = lv_indev_create();
        if (p->ptr == NULL) {
            return NULL;
        }
        lv_indev_set_type(p->ptr, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(p->ptr, ptr_read);
        lv_indev_set_user_data(p->ptr, p);
        lv_indev_set_display(p->ptr, d);
        lv_indev_set_mode(p->ptr, LV_INDEV_MODE_EVENT);
    }
    return p->ptr;
}

/* The topmost object under (x, y), popups first. */
static lv_obj_t *obj_at(lv_display_t *d, int x, int y)
{
    lv_point_t pt = { x, y };
    lv_obj_t  *o  = lv_indev_search_obj(lv_display_get_layer_top(d), &pt);

    return (o != NULL) ? o : lv_indev_search_obj(lv_display_get_screen_active(d), &pt);
}

static bool scrolls_y(lv_obj_t *o)
{
    return lv_obj_is_scrollable(o)
        && (lv_obj_get_scroll_dir(o) & LV_DIR_VER)
        && lv_obj_get_scroll_top(o) + lv_obj_get_scroll_bottom(o) > 0;
}

/* The nearest object at or above `o` that scrolls vertically. */
static lv_obj_t *scroller_of(lv_obj_t *o)
{
    for (; o != NULL; o = lv_obj_get_parent(o)) {
        if (scrolls_y(o)) {
            return o;
        }
    }
    return NULL;
}

/* Scroll `o` so its thumb's top sits at y - grab, from the track the scrollbar runs in. */
static void scrollbar_drag(lv_obj_t *o, int y, int grab)
{
    lv_area_t hor, ver;

    lv_obj_get_scrollbar_area(o, &hor, &ver);

    lv_area_t box;
    lv_obj_get_coords(o, &box);

    const int32_t range   = lv_obj_get_scroll_top(o) + lv_obj_get_scroll_bottom(o);
    const int32_t thumb_h = lv_area_get_height(&ver);
    const int32_t top     = box.y1 + lv_obj_get_style_pad_top(o, LV_PART_SCROLLBAR);
    const int32_t track_h = lv_obj_get_height(o) - lv_obj_get_style_pad_top(o, LV_PART_SCROLLBAR)
                            - lv_obj_get_style_pad_bottom(o, LV_PART_SCROLLBAR);
    const int32_t travel  = track_h - thumb_h;

    if (range <= 0 || travel <= 0) {
        return;
    }
    int32_t pos = y - grab - top;
    if (pos < 0) {
        pos = 0;
    }
    if (pos > travel) {
        pos = travel;
    }
    lv_obj_scroll_to_y(o, (int32_t)((int64_t)pos * range / travel), LV_ANIM_OFF);
}

/* A press on the right edge of something that scrolls: that object, and where on the thumb. */
static lv_obj_t *scrollbar_hit(lv_display_t *d, int x, int y, int *grab)
{
    lv_obj_t *o = scroller_of(obj_at(d, x, y));
    lv_area_t box;

    if (o == NULL) {
        return NULL;
    }
    lv_obj_get_coords(o, &box);
    if (x < box.x2 - SCROLLBAR_GRAB_W || x > box.x2) {
        return NULL;
    }
    lv_area_t hor, ver;
    lv_obj_get_scrollbar_area(o, &hor, &ver);
    if (lv_area_get_height(&ver) <= 0) {
        return NULL;
    }
    *grab = (y >= ver.y1 && y <= ver.y2) ? y - ver.y1 : lv_area_get_height(&ver) / 2;
    return o;
}

void espix_lv_pointer_feed(lv_display_t *d, int x, int y, bool down)
{
    port_disp_t *p = port(d);

    if (p == NULL || espix_lv_pointer(d) == NULL) {
        return;
    }
    if (p->sb != NULL) {
        if (!lv_obj_is_in_widget_tree(p->sb) || !down) {
            p->sb = NULL;
        } else {
            scrollbar_drag(p->sb, y, p->sb_grab);
        }
        return;
    }
    if (down && !p->pdown) {
        p->sb = scrollbar_hit(d, x, y, &p->sb_grab);
        if (p->sb != NULL) {
            scrollbar_drag(p->sb, y, p->sb_grab);
            return;
        }
    }
    p->px    = (int16_t)x;
    p->py    = (int16_t)y;
    p->pdown = down;

    /* LVGL looks for what a moving pointer hovers on the default display, not the indev's. */
    lv_display_t *was = lv_display_get_default();
    lv_display_set_default(d);
    lv_indev_read(p->ptr);
    lv_display_set_default(was);
}

bool espix_lv_pointer_grabbed(lv_display_t *d)
{
    const port_disp_t *p = port(d);

    return p != NULL && p->sb != NULL;
}

uint32_t espix_lv_event_wheel(void)
{
    if (s_wheel_id == 0) {
        s_wheel_id = lv_event_register_id();
    }
    return s_wheel_id;
}

void espix_lv_wheel(lv_display_t *d, int x, int y, int notches)
{
    lv_obj_t *hit = (d != NULL) ? obj_at(d, x, y) : NULL;
    lv_obj_t *o   = scroller_of(hit);

    if (notches == 0 || hit == NULL) {
        return;
    }
    if (o != NULL) {
        lv_obj_scroll_by_bounded(o, 0, -notches * WHEEL_STEP, LV_ANIM_OFF);
        return;
    }
    lv_obj_send_event(hit, espix_lv_event_wheel(), &notches);
}

static void kbd_read(lv_indev_t *in, lv_indev_data_t *data)
{
    port_disp_t *p = lv_indev_get_user_data(in);

    data->key   = p->key;
    data->state = p->kdown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_group_t *espix_lv_group(lv_display_t *d)
{
    port_disp_t *p = port(d);

    if (p == NULL) {
        return NULL;
    }
    if (p->group == NULL) {
        p->group = lv_group_create();
        p->kbd   = lv_indev_create();
        if (p->group == NULL || p->kbd == NULL) {
            return NULL;
        }
        lv_indev_set_type(p->kbd, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(p->kbd, kbd_read);
        lv_indev_set_user_data(p->kbd, p);
        lv_indev_set_display(p->kbd, d);
        lv_indev_set_mode(p->kbd, LV_INDEV_MODE_EVENT);
        lv_indev_set_group(p->kbd, p->group);
    }
    return p->group;
}

void espix_lv_key_feed(lv_display_t *d, uint32_t key, bool down)
{
    port_disp_t *p = port(d);

    if (p == NULL || key == 0 || espix_lv_group(d) == NULL) {
        return;
    }
    p->key   = key;
    p->kdown = down;
    lv_indev_read(p->kbd);
}

uint32_t espix_lv_keysym(uint32_t keysym)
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
