/*
 * An LVGL draw unit for the PPA: large opaque fills, through espix's own fill so they share
 * its arbiter, its bounded wait and its size threshold. LVGL's stock PPA unit has none of
 * those -- it waits for ever, bypasses the arbiter the JPEG codec shares, and sends even a
 * 32x32 fill to an engine that is 4x slower than the CPU there.
 *
 * Only a display's own buffer (its surface) is taken: it is cache-line aligned and unpadded,
 * which the PPA needs. Anything the fill cannot take goes to LVGL's software fill.
 */

#include "soc/soc_caps.h"

#if SOC_PPA_SUPPORTED

#include "lvgl.h"
#include "lvgl_private.h"

#include "espix_display.h"
#include "espix_lvgl.h"
#include "lvgl_port_priv.h"

/* Unique among the units built in: LVGL's software unit is 1, its stock PPA unit 80. */
#define UNIT_ID    81
/* Below 100 is "better than software"; the software unit scores 100. */
#define UNIT_SCORE 70
/*
 * The PPA waits until the drawing threads are idle, so a fill has to save more than their
 * lost parallelism: About's 49k-pixel background went 3.6 to 4.4 ms on it, a 270k one gained.
 */
#define UNIT_MIN_PX (64 * 1024)

static bool s_on = true;

void espix_lv_accel_set(bool on)
{
    s_on = on;
}

bool espix_lv_accel(void)
{
    return s_on;
}

static bool takes(const lv_draw_task_t *t)
{
    const lv_layer_t         *layer = t->target_layer;
    const lv_draw_fill_dsc_t *d     = t->draw_dsc;
    lv_area_t                 a;

    if (!s_on || t->type != LV_DRAW_TASK_TYPE_FILL || layer == NULL || layer->parent != NULL
        || layer->color_format != LV_COLOR_FORMAT_RGB565) {
        return false;
    }
    if (d->radius != 0 || d->grad.dir != LV_GRAD_DIR_NONE || d->opa < LV_OPA_MAX || t->opa < LV_OPA_MAX) {
        return false;
    }
    return lv_area_intersect(&a, &t->area, &t->clip_area) && lv_area_get_size(&a) >= UNIT_MIN_PX;
}

static int32_t unit_evaluate(lv_draw_unit_t *u, lv_draw_task_t *t)
{
    (void)u;
    if (!takes(t)) {
        return 0;
    }
    if (t->preference_score > UNIT_SCORE) {
        t->preference_score       = UNIT_SCORE;
        t->preferred_draw_unit_id = UNIT_ID;
    }
    return 1;
}

static void fill(lv_draw_task_t *t)
{
    lv_layer_t         *layer = t->target_layer;
    lv_draw_buf_t      *buf   = layer->draw_buf;
    lv_draw_fill_dsc_t *d     = t->draw_dsc;
    lv_area_t           a;

    if (!lv_area_intersect(&a, &t->area, &t->clip_area)) {
        return;
    }
    lv_area_move(&a, -layer->buf_area.x1, -layer->buf_area.y1);

    const int  w    = (int)buf->header.w;
    const bool flat = buf->header.cf == LV_COLOR_FORMAT_RGB565 && buf->header.stride == (uint32_t)w * 2;

    if (flat && espix_display_accel_fill((espix_px_t *)buf->data, w, (int)buf->header.h,
                                         (espix_rect_t){ a.x1, a.y1, lv_area_get_width(&a), lv_area_get_height(&a) },
                                         lv_color_to_u16(d->color))) {
        return;
    }
    lv_draw_sw_fill(t, d, &t->area);
}

/* The PPA's cache maintenance covers whole rows: no other unit may be drawing into them. */
static bool others_drawing(const lv_layer_t *layer, const lv_draw_unit_t *self)
{
    for (const lv_draw_task_t *t = layer->draw_task_head; t != NULL; t = t->next) {
        if (t->state == LV_DRAW_TASK_STATE_IN_PROGRESS && t->draw_unit != self) {
            return true;
        }
    }
    return false;
}

static int32_t unit_dispatch(lv_draw_unit_t *u, lv_layer_t *layer)
{
    if (others_drawing(layer, u)) {
        return LV_DRAW_UNIT_IDLE;
    }
    lv_draw_task_t *t = lv_draw_get_available_task(layer, NULL, UNIT_ID);

    if (t == NULL || t->preferred_draw_unit_id != UNIT_ID) {
        return LV_DRAW_UNIT_IDLE;
    }
    if (lv_draw_layer_alloc_buf(layer) == NULL) {
        return LV_DRAW_UNIT_IDLE;
    }
    t->state     = LV_DRAW_TASK_STATE_IN_PROGRESS;
    t->draw_unit = u;
    fill(t);
    t->state = LV_DRAW_TASK_STATE_FINISHED;
    lv_draw_dispatch_request();
    return 1;
}

void espix_lv_draw_ppa_init(void)
{
    lv_draw_unit_t *u = lv_draw_create_unit(sizeof(lv_draw_unit_t));

    if (u == NULL) {
        return;
    }
    u->name        = "espix PPA";
    u->evaluate_cb = unit_evaluate;
    u->dispatch_cb = unit_dispatch;
}

#endif
