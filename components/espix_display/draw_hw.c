/*
 * Lists of rectangles on the 2D-DMA and the PPA (espix_draw.h).
 *
 * The DMA follows chains of descriptors, and the PPA's blender takes them as one long run of
 * pixels. So a list becomes steps, each a chain for one engine with one setting, and the
 * interrupt at the end of a step starts the next: the caller sleeps once.
 *
 * On IDF's 2D-DMA driver and its register helpers, not on esp_driver_ppa, which starts one
 * rectangle at a time.
 */
#include "soc/soc_caps.h"

#include "espix_dma2d.h"
#include "espix_draw.h"

#if SOC_PPA_SUPPORTED

#include <stdio.h>
#include <sys/param.h>

#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_private/dma2d.h"
#include "esp_private/periph_ctrl.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hal/color_hal.h"
#include "hal/ppa_hal.h"
#include "hal/ppa_ll.h"
#include "soc/dma2d_channel.h"

#include "espix_kernel.h"
#include "espix_mem.h"

#define TAG "draw"

#define RECTS     64                    /* in one go */
#define PIXELS    (2 * 1024 * 1024)     /* and this many, so the next user waits 60 ms at most */
#define WAIT_MS   250
#define REST_US   (1000 * 1000)
#ifdef CONFIG_CACHE_L2_CACHE_LINE_SIZE
#define LINE      ((unsigned)CONFIG_CACHE_L2_CACHE_LINE_SIZE)
#else
#define LINE      64u                   /* of the cache */
#endif
#define SOURCES   4
#define FIELD_MAX 16383                 /* a descriptor's and the PPA's sizes have 14 bits */

typedef enum { E_COPY, E_FILL, E_CONVERT, E_BLEND, E_SCALE } engine_t;

typedef struct {
    uint8_t      engine;
    uint8_t      alpha;
    bool         flat;                  /* E_BLEND: one colour and alpha, no source */
    espix_fmt_t  from, to;
    uint32_t     color;
    uint16_t     kx, ky;                /* E_SCALE: sixteenths */
    uint8_t      turn;                  /* E_SCALE: ESPIX_DRAW_* */
    int          first, n;
    uint32_t     px;
    uint16_t     bw, bh;                /* a fill ends after bw * bh pixels; the others by their chains */
    espix_rect_t box;                   /* around its rectangles */
} step_t;

typedef struct { const espix_pic_t *pic; int y0, y1; } rows_t;

/* A descriptor of each rectangle for the target, the source and, for E_BLEND, what is under it. */
enum { D_OUT, D_IN, D_UNDER, D_KINDS };

typedef struct {
    dma2d_descriptor_t d[D_KINDS][RECTS];
    espix_rect_t       r[RECTS];
    step_t             step[RECTS];
    int                nrects, nsteps;
    uint32_t           px;
    rows_t             out, src[SOURCES];
    int                nsrc;
    rows_t            *from;            /* of src, the last rectangle's */
    const uint32_t    *colors[2];       /* of INDEX8 sources, for E_CONVERT and for E_BLEND: each has a table */
} plan_t;

static dma2d_pool_handle_t   s_pool;
static ppa_hal_context_t     s_ppa;
static SemaphoreHandle_t     s_done;
static plan_t               *s_plan;
static dma2d_trans_config_t  s_cfg;
static uint32_t              s_trans[8];        /* a dma2d_trans_t, which is opaque */
static volatile int          s_at;
static volatile bool         s_running, s_stop;
static uint32_t              s_plans;           /* run to their end */
static bool                  s_fault_now;       /* the last one was not */
static int64_t               s_rest_us;         /* until then after a fault, all is software's */
static uint32_t              s_faults;
static char                  s_fault[96];

/* ------------------------------------------------------------------ */
/* Running a plan                                                      */
/* ------------------------------------------------------------------ */

static bool on_picked(uint32_t n, const dma2d_trans_channel_info_t *ch, void *arg);

static void enqueue(void)
{
    const step_t *s = &s_plan->step[s_at];

    s_cfg = (dma2d_trans_config_t){
        .tx_channel_num = (s->engine == E_FILL) ? 0 : (s->engine == E_BLEND) ? 2 : 1,
        .rx_channel_num = 1,
        .channel_flags  = (s->engine == E_COPY) ? DMA2D_CHANNEL_FUNCTION_FLAG_SIBLING : 0,
        .on_job_picked  = on_picked,
    };
    (void)dma2d_enqueue(s_pool, &s_cfg, (dma2d_trans_t *)s_trans);
}

static bool on_eof(dma2d_channel_handle_t ch, dma2d_event_data_t *ev, void *arg)
{
    (void)ch, (void)ev, (void)arg;
    BaseType_t woken = pdFALSE;

    if (s_stop) {
        return false;
    }
    if (++s_at < s_plan->nsteps) {
        enqueue();
        return false;
    }
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

static uint32_t mode_of(espix_fmt_t f)
{
    return (f == ESPIX_FMT_RGB565) ? PPA_BLEND_COLOR_MODE_RGB565
         : (f == ESPIX_FMT_A8)     ? PPA_BLEND_COLOR_MODE_A8 : PPA_BLEND_COLOR_MODE_ARGB8888;
}

#define INDEX8_MODE 4       /* the manual's, for either picture; IDF's helpers have not got it */

/* A source's own alpha, times the job's. */
static ppa_alpha_update_mode_t alpha_mode(const step_t *s)
{
    const bool own = !s->flat && (s->from == ESPIX_FMT_ARGB8888 || espix_fmt_bpp(s->from) == 1);

    return !own ? PPA_ALPHA_FIX_VALUE : (s->alpha < 255) ? PPA_ALPHA_SCALE : PPA_ALPHA_NO_CHANGE;
}

static void blender_set(const step_t *s)
{
    ppa_dev_t *const dev = s_ppa.dev;

    ppa_ll_blend_set_tx_color_mode(dev, mode_of(s->to));
    ppa_ll_blend_set_block_size(dev, s->bw, s->bh);
    if (s->engine == E_FILL) {
        uint32_t c = s->color;
        ppa_ll_blend_configure_filling_block_color(dev, (ppa_fill_color_mode_t)mode_of(s->to), &c);
        return;
    }
    const espix_fmt_t         under = (s->engine == E_CONVERT) ? s->from : s->to;
    color_pixel_rgb888_data_t ink   = { .b = s->color, .g = s->color >> 8, .r = s->color >> 16 };
    color_pixel_rgb888_data_t top   = { .b = 255, .g = 255, .r = 255 }, none = { 0 };

    ppa_ll_blend_set_rx_bg_color_mode(dev, mode_of(under));
    ppa_ll_blend_configure_rx_bg_alpha(dev, (under == ESPIX_FMT_ARGB8888 || under == ESPIX_FMT_INDEX8) ? PPA_ALPHA_NO_CHANGE : PPA_ALPHA_FIX_VALUE, 255);
    ppa_ll_blend_configure_rx_bg_ck_range(dev, &top, &none);
    ppa_ll_blend_configure_rx_fg_ck_range(dev, &top, &none);
    if (s->engine == E_CONVERT) {
        /* Left at A8, it would wait for an alpha from a source that is not there. */
        ppa_ll_blend_set_rx_fg_color_mode(dev, PPA_BLEND_COLOR_MODE_ARGB8888);
    } else {
        ppa_ll_blend_set_rx_fg_color_mode(dev, s->flat ? PPA_BLEND_COLOR_MODE_A8 : mode_of(s->from));
        ppa_ll_blend_set_rx_fg_fix_rgb(dev, &ink);
        ppa_ll_blend_configure_rx_fg_alpha(dev, alpha_mode(s), s->alpha);
    }
    if (s->from == ESPIX_FMT_INDEX8 && s->engine == E_CONVERT) {
        dev->blend_color_mode.blend0_rx_cm = INDEX8_MODE;
    } else if (s->from == ESPIX_FMT_INDEX8) {
        dev->blend_color_mode.blend1_rx_cm = INDEX8_MODE;
    }
}

static void scaler_set(const step_t *s)
{
    ppa_dev_t *const dev = s_ppa.dev;

    ppa_ll_srm_set_rx_color_mode(dev, (ppa_srm_color_mode_t)mode_of(s->from));
    ppa_ll_srm_set_tx_color_mode(dev, (ppa_srm_color_mode_t)mode_of(s->to));
    ppa_ll_srm_configure_rx_alpha(dev, (s->from == ESPIX_FMT_ARGB8888) ? PPA_ALPHA_NO_CHANGE : PPA_ALPHA_FIX_VALUE, 255);
    /* Its quarter turn goes against the clock: an exchange, then a flip of y. */
    const bool swap = (s->turn & ESPIX_DRAW_EXCHANGE) != 0;
    ppa_ll_srm_set_rotation_angle(dev, swap ? PPA_SRM_ROTATION_ANGLE_90 : PPA_SRM_ROTATION_ANGLE_0);
    ppa_ll_srm_set_scaling_x(dev, s->kx / 16, s->kx % 16);
    ppa_ll_srm_set_scaling_y(dev, s->ky / 16, s->ky % 16);
    ppa_ll_srm_enable_mirror_x(dev, (s->turn & ESPIX_DRAW_FLIP_X) != 0);
    ppa_ll_srm_enable_mirror_y(dev, ((s->turn & ESPIX_DRAW_FLIP_Y) != 0) != swap);
}

static void connect(dma2d_channel_handle_t ch, dma2d_trigger_peripheral_t periph, int id, const dma2d_descriptor_t *d)
{
    const dma2d_trigger_t          t  = { .periph = periph, .periph_sel_id = id };
    const dma2d_transfer_ability_t ab = {
        .access_ext_mem = true, .data_burst_length = 128, .desc_burst_en = true, .mb_size = DMA2D_MACRO_BLOCK_SIZE_NONE,
    };

    dma2d_connect(ch, &t);
    dma2d_set_transfer_ability(ch, &ab);
    dma2d_set_desc_addr(ch, (intptr_t)d);
}

/* The channels a step asked for are free: start it. In the caller's context or the interrupt's. */
static bool on_picked(uint32_t n, const dma2d_trans_channel_info_t *ch, void *arg)
{
    (void)arg;
    static const struct { uint8_t periph; int8_t out, in, under; } id[] = {
        [E_COPY]    = { DMA2D_TRIG_PERIPH_M2M, SOC_DMA2D_TRIG_PERIPH_M2M_RX, SOC_DMA2D_TRIG_PERIPH_M2M_TX, 0 },
        [E_FILL]    = { DMA2D_TRIG_PERIPH_PPA_BLEND, SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_RX, 0, 0 },
        [E_CONVERT] = { DMA2D_TRIG_PERIPH_PPA_BLEND, SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_RX, SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_BG_TX, 0 },
        [E_BLEND]   = { DMA2D_TRIG_PERIPH_PPA_BLEND, SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_RX, SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_FG_TX,
                        SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_BG_TX },
        [E_SCALE]   = { DMA2D_TRIG_PERIPH_PPA_SRM, SOC_DMA2D_TRIG_PERIPH_PPA_SRM_RX, SOC_DMA2D_TRIG_PERIPH_PPA_SRM_TX, 0 },
    };
    const step_t *const s = &s_plan->step[s_at];
    dma2d_channel_handle_t out = NULL, in = NULL, under = NULL;

    for (uint32_t i = 0; i < n; i++) {
        if (ch[i].dir == DMA2D_CHANNEL_DIRECTION_RX) {
            out = ch[i].chan;
        } else if (in == NULL) {
            in = ch[i].chan;
        } else {
            under = ch[i].chan;
        }
    }
    if (s->engine == E_SCALE) {
        ppa_ll_srm_reset(s_ppa.dev);
        scaler_set(s);
    } else if (s->engine != E_COPY) {
        ppa_ll_blend_reset(s_ppa.dev);
        blender_set(s);
    }
    connect(out, id[s->engine].periph, id[s->engine].out, &s_plan->d[D_OUT][s->first]);
    dma2d_rx_event_callbacks_t cb = { .on_recv_eof = on_eof };
    dma2d_register_rx_event_callbacks(out, &cb, NULL);
    if (in != NULL) {
        connect(in, id[s->engine].periph, id[s->engine].in, &s_plan->d[D_IN][s->first]);
        if (s->engine == E_SCALE) {
            const dma2d_dscr_port_mode_config_t block = { .block_h = 34, .block_v = 34 };
            dma2d_configure_dscr_port_mode(in, &block);
        }
        dma2d_start(in);
    }
    if (under != NULL) {
        connect(under, id[s->engine].periph, id[s->engine].under, &s_plan->d[D_UNDER][s->first]);
        dma2d_start(under);
    }
    dma2d_start(out);
    if (s->engine == E_SCALE) {
        ppa_ll_srm_start(s_ppa.dev);
    } else if (s->engine != E_COPY) {
        ppa_ll_blend_start(s_ppa.dev, (s->engine == E_FILL)    ? PPA_LL_BLEND_TRANS_MODE_FILL
                                    : (s->engine == E_CONVERT) ? PPA_LL_BLEND_TRANS_MODE_BYPASS_BLEND
                                                               : PPA_LL_BLEND_TRANS_MODE_BLEND);
    }
    return false;
}

static void ppa_reset(void)
{
    PERIPH_RCC_ATOMIC() {
        ppa_ll_enable_bus_clock(true);
        ppa_ll_reset_register();
    }
    ppa_hal_init(&s_ppa);
    ppa_ll_blend_enable_clut_mem(s_ppa.dev);
    ppa_ll_configure_clut_access_mode(s_ppa.dev, false);
}

static bool ready(void)
{
    static bool s_failed;

    if (s_plan != NULL || s_failed) {
        return s_plan != NULL;
    }
    s_done = xSemaphoreCreateBinary();
    plan_t *p = heap_caps_aligned_calloc(LINE, 1, (sizeof(*p) + LINE - 1) & ~(LINE - 1), ESPIX_RAM);
    if (s_done == NULL || p == NULL || SIZEOF_DMA2D_TRANS_T > sizeof(s_trans)
        || dma2d_acquire_pool(&(dma2d_pool_config_t){ .pool_id = 0 }, &s_pool) != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no 2D-DMA; drawing in software");
        s_failed = true;
        return false;
    }
    ppa_reset();
    s_plan = p;
    return true;
}

static void sync_rows(const rows_t *r, int flags)
{
    const size_t    row = (size_t)r->pic->stride * espix_fmt_bpp(r->pic->fmt);
    const uintptr_t a   = ((uintptr_t)r->pic->px + r->y0 * row) & ~(uintptr_t)(LINE - 1);
    const uintptr_t b   = ((uintptr_t)r->pic->px + r->y1 * row + LINE - 1) & ~(uintptr_t)(LINE - 1);

    (void)esp_cache_msync((void *)a, b - a, flags);
}

void espix_draw_hw_abort(void)
{
    bool yield = false;

    if (!s_running) {
        return;
    }
    s_stop    = true;
    s_running = false;
    (void)dma2d_force_end((dma2d_trans_t *)s_trans, &yield);
    ppa_reset();
}

static void plan_clear(void)
{
    s_plan->nrects = s_plan->nsteps = s_plan->nsrc = 0;
    s_plan->px      = 0;
    s_plan->out.pic = NULL;
    s_plan->colors[0] = s_plan->colors[1] = NULL;
    s_fault_now     = false;
}

/* Run what is planned, and start a new plan. */
static bool flush(void)
{
    plan_t *const p  = s_plan;
    bool          ok = true;

    if (p->nrects > 0) {
        for (int i = 0; p->colors[0] != NULL && i < 256; i++) {
            ppa_ll_blend_wr_rx_bg_clut_data_by_mem(s_ppa.dev, i, p->colors[0][i]);
        }
        for (int i = 0; p->colors[1] != NULL && i < 256; i++) {
            ppa_ll_blend_wr_rx_fg_clut_data_by_mem(s_ppa.dev, i, p->colors[1][i]);
        }
        for (int i = 0; i < p->nsrc; i++) {
            sync_rows(&p->src[i], ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }
        sync_rows(&p->out, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
        (void)esp_cache_msync(p->d, sizeof(p->d), ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        (void)xSemaphoreTake(s_done, 0);
        s_at   = 0;
        s_stop = false;
        s_running = true;
        enqueue();
        ok = xSemaphoreTake(s_done, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE;
        if (!ok) {
            const step_t *s = &p->step[s_at];
            snprintf(s_fault, sizeof(s_fault), "step %d of %d, engine %d: %d rectangles, %u pixels",
                     s_at + 1, p->nsteps, s->engine, s->n, (unsigned)s->px);
            espix_draw_hw_abort();
            s_faults++;
            s_rest_us = esp_timer_get_time() + REST_US;
            espix_klog(ESPIX_KLOG_ERROR, TAG, "stopped after %d ms, and drawn in software: %s", WAIT_MS, s_fault);
        }
        s_running = false;
        /* Whoever read those rows meanwhile, as the VNC encoder may, has their old pixels in the cache. */
        sync_rows(&p->out, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    }
    plan_clear();
    s_plans    += ok;
    s_fault_now = !ok;
    return ok;
}

/* ------------------------------------------------------------------ */
/* Planning                                                            */
/* ------------------------------------------------------------------ */

/* A descriptor's words: the bit-fields cost more than the rest of a job. */
typedef struct {
    uint32_t size, pic, at;
    void    *px, *next;
} words_t;

_Static_assert(sizeof(words_t) <= sizeof(dma2d_descriptor_t), "a descriptor holds them");

#define LAST (1u << 30)

static inline void describe(dma2d_descriptor_t *d, const espix_pic_t *pic, uint32_t bpp, int x, int y, int w, int h)
{
    words_t *const v = (words_t *)d;

    v->size = (uint32_t)h | (uint32_t)w << 14 | 1u << 29 | LAST | (uint32_t)DMA2D_DESCRIPTOR_BUFFER_OWNER_DMA << 31;
    v->pic  = (uint32_t)pic->h | (uint32_t)pic->stride << 14 | (bpp == 1 ? 1 : bpp + 1) << 28;
    v->at   = (uint32_t)y | (uint32_t)x << 14;
    v->px   = pic->px;
    v->next = NULL;
}

static inline void link_to(dma2d_descriptor_t *d, dma2d_descriptor_t *next)
{
    ((words_t *)d)->size &= ~LAST;
    ((words_t *)d)->next  = next;
}

/* Sizes that come to exactly px pixels, or false. */
static bool block_of(uint32_t px, uint16_t *w, uint16_t *h)
{
    const uint32_t from = (px + FIELD_MAX - 1) / FIELD_MAX;

    for (uint32_t k = from; k < from + 48 && k <= FIELD_MAX; k++) {
        if (px % k == 0) {
            *w = px / k, *h = k;
            return true;
        }
    }
    return false;
}

static bool meet(const espix_rect_t *a, const espix_rect_t *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* May the rectangle join the step before it? The blender reads ahead, so what it blends on must be written. */
static bool joins(const plan_t *p, const step_t *last, const step_t *s, const espix_rect_t *to)
{
    uint16_t w, h;

    if (last->engine != s->engine || s->engine == E_SCALE || last->from != s->from || last->alpha != s->alpha
        || last->color != s->color || last->flat != s->flat) {
        return false;
    }
    if (s->engine == E_FILL && !block_of(last->px + s->px, &w, &h)) {
        return false;
    }
    if (s->engine != E_BLEND || !meet(&last->box, to)) {
        return true;
    }
    for (int i = last->first; i < p->nrects; i++) {
        if (meet(&p->r[i], to)) {
            return false;
        }
    }
    return true;
}

static void rows_add(rows_t *r, const espix_pic_t *pic, int y, int h)
{
    if (r->pic == NULL) {
        *r = (rows_t){ pic, y, y + h };
    }
    r->y0 = MIN(r->y0, y);
    r->y1 = MAX(r->y1, y + h);
}

/* Room for one more rectangle from src, by a new plan if need be. */
static bool room(const espix_pic_t *src, uint32_t px, rows_t **rows)
{
    plan_t *const p = s_plan;

    for (int go = 0;; go++) {
        *rows = NULL;
        for (int i = 0; i < p->nsrc && src != NULL; i++) {
            if (p->src[i].pic->px == src->px) {
                *rows = &p->src[i];
            }
        }
        if (go > 0 || (p->nrects < RECTS && (p->nrects == 0 || p->px + px <= PIXELS)
                       && (src == NULL || *rows != NULL || p->nsrc < SOURCES))) {
            break;
        }
        if (!flush()) {
            return false;
        }
    }
    if (src != NULL && *rows == NULL) {
        *rows  = &p->src[p->nsrc++];
        **rows = (rows_t){ 0 };
    }
    return true;
}

static inline void box_add(espix_rect_t *box, const espix_rect_t *r)
{
    const int x1 = MAX(box->x + box->w, r->x + r->w), y1 = MAX(box->y + box->h, r->y + r->h);

    box->x = MIN(box->x, r->x), box->y = MIN(box->y, r->y);
    box->w = x1 - box->x, box->h = y1 - box->y;
}

static bool plan(const espix_pic_t *dst, const espix_pic_t *src, const step_t *want, const espix_rect_t *rto, const espix_rect_t *rfrom)
{
    plan_t *const      p  = s_plan;
    const espix_rect_t to = *rto, from = *rfrom;
    step_t             s  = *want;
    rows_t            *rows;
    const uint32_t   **table = &p->colors[want->engine == E_BLEND];
    const uint32_t    *mine  = (want->from == ESPIX_FMT_INDEX8 && src != NULL) ? espix_pic_colors(src) : NULL;

    s.px = (uint32_t)to.w * to.h;
    if ((mine != NULL && *table != NULL && *table != mine && !flush()) || !room(src, s.px, &rows)) {
        return false;
    }
    if (mine != NULL) {
        *table = mine;
    }
    const int           i    = p->nrects;
    step_t             *last = (p->nsteps > 0) ? &p->step[p->nsteps - 1] : NULL;
    dma2d_descriptor_t *out  = &p->d[D_OUT][i], *in = &p->d[D_IN][i], *under = &p->d[D_UNDER][i];

    describe(out, dst, espix_fmt_bpp(s.to), to.x, to.y, to.w, to.h);
    if (s.engine == E_SCALE) {
        describe(out, dst, espix_fmt_bpp(s.to), to.x, to.y, 2, 2);  /* the scaler says where each block goes */
    }
    if (s.flat) {
        describe(in, dst, 1, to.x, to.y, to.w, to.h);       /* read and not used: any memory will do */
    } else if (src != NULL) {
        describe(in, src, espix_fmt_bpp(s.from), from.x, from.y, from.w, from.h);
        rows_add(rows, src, from.y, from.h);
        p->from = rows;
    }
    if (s.engine == E_BLEND) {
        describe(under, dst, espix_fmt_bpp(s.to), to.x, to.y, to.w, to.h);
    }
    if (last != NULL && joins(p, last, &s, &to)) {
        for (int k = 0; k < D_KINDS; k++) {
            link_to(&p->d[k][i - 1], &p->d[k][i]);
        }
        last->n++;
        last->px += s.px;
    } else {
        last        = &p->step[p->nsteps++];
        *last       = s;
        last->first = i;
        last->n     = 1;
    }
    if (last->n == 1) {
        last->bw = to.w, last->bh = to.h, last->box = to;
    } else {
        if (s.engine == E_FILL) {
            (void)block_of(last->px, &last->bw, &last->bh);
        }
        box_add(&last->box, &to);
    }
    rows_add(&p->out, dst, to.y, to.h);
    p->r[i] = to;
    p->nrects++;
    p->px += s.px;
    return true;
}

/* A stretch of a scaled axis: `n` pixels from `src` become `m` from `dst`, by k/16. */
typedef struct {
    int src, dst, n, m, k;
} run_t;

#define PARTS 5
#define RUNS  (2 * PARTS + 1)

/*
 * The PPA scales by sixteenths and leaves out what a size in between needs more. So that is made of runs at the step
 * below it and at the one above, of 16-pixel blocks, which any step makes whole. The larger step is in the middle of
 * every 256 pixels, which keeps all of it within two pixels of its place, four in a strong reduction.
 */
static int scale_runs(int from, int to, run_t out[RUNS])
{
    int k = to * 16 / from;
    if (from * k / 16 != to && from * (k + 1) / 16 == to) {
        k++;
    }
    const int up = to - from * k / 16, blocks = from / 16;
    const int parts = (up > 0) ? MIN((from + 255) / 256, PARTS) : 1;
    int n = 0;
    for (int p = 0, done = 0; p < parts; p++) {
        const int end   = blocks * (p + 1) / parts;
        const int large = (up > 0) ? up * end / blocks - up * done / blocks : 0, small = end - done - large;
        const int len[3] = { small / 2, large, small - small / 2 };
        for (int i = 0; i < 3; i++) {
            const int step = (i == 1) ? k + 1 : k;
            const int px   = len[i] * 16 + ((i == 2 && p == parts - 1) ? from % 16 : 0);
            if (n > 0 && out[n - 1].k == step) {
                out[n - 1].n += px;
            } else if (px > 0) {
                out[n++] = (run_t){ .n = px, .k = step };
            }
        }
        done = end;
    }
    int made = 0;
    for (int i = 0, src = 0, dst = 0; i < n; i++) {
        run_t r = out[i];
        r.src = src, r.dst = dst, r.m = r.n * r.k / 16;
        src += r.n, dst += r.m;
        if (r.m > 0) {
            out[made++] = r;
        }
    }
    return made;
}

static bool plan_scaled(const espix_pic_t *dst, const espix_draw_t *j)
{
    /* The target's size along the source's own x and y. */
    const bool swap = (j->flags & ESPIX_DRAW_EXCHANGE) != 0;
    const int  tw = swap ? j->to.h : j->to.w, th = swap ? j->to.w : j->to.h;

    if (j->from.w < 16 || j->from.h < 16 || tw > j->from.w * 255 || th > j->from.h * 255 || tw * 16 < j->from.w || th * 16 < j->from.h
        || j->to.x < 0 || j->to.y < 0 || j->to.x + j->to.w > dst->w || j->to.y + j->to.h > dst->h) {
        return false;
    }
    run_t     xs[RUNS], ys[RUNS];
    const int nx = scale_runs(j->from.w, tw, xs), ny = scale_runs(j->from.h, th, ys);

    for (int i = 0; i < nx * ny; i++) {
        const run_t *const x = &xs[i % nx], *const y = &ys[i / nx];
        const step_t       s = {
            .engine = E_SCALE, .alpha = 255, .from = j->src->fmt, .to = dst->fmt, .kx = x->k, .ky = y->k, .turn = j->flags & ESPIX_DRAW_TURN,
        };
        const espix_rect_t from = { j->from.x + x->src, j->from.y + y->src, x->n, y->n };
        espix_rect_t       to   = { swap ? y->dst : x->dst, swap ? x->dst : y->dst, swap ? y->m : x->m, swap ? x->m : y->m };

        to.x = j->to.x + ((j->flags & ESPIX_DRAW_FLIP_X) ? j->to.w - to.x - to.w : to.x);
        to.y = j->to.y + ((j->flags & ESPIX_DRAW_FLIP_Y) ? j->to.h - to.y - to.h : to.y);
        if (!plan(dst, j->src, &s, &to, &from)) {
            return false;
        }
    }
    return nx > 0 && ny > 0;
}

/* The DMA takes the size of a picture on trust, and a target's cache lines have to be its own. */
bool espix_draw_hw_reaches(const espix_pic_t *p)
{
    return ((uintptr_t)p->px & (LINE - 1)) == 0 && p->stride <= FIELD_MAX && p->h <= FIELD_MAX
        && (esp_ptr_external_ram(p->px) || esp_ptr_internal(p->px));
}

static bool plan_job(const espix_pic_t *dst, const espix_draw_t *job)
{
    espix_draw_t j = *job;

    if (!espix_draw_clip(dst, &j)) {
        return true;
    }
    step_t s = { .alpha = j.alpha, .color = 0, .to = dst->fmt };

    if (j.op == ESPIX_DRAW_FILL) {
        const uint32_t a = (j.color >> 24) * j.alpha / 255;
        if (a == 0) {
            return true;
        }
        s.engine = (a == 255) ? E_FILL : E_BLEND;
        s.flat   = a < 255;
        s.alpha  = a;
        s.color  = j.color;
        return plan(dst, NULL, &s, &j.to, &j.to);
    }
    /* A copy within a picture has an order of its own. */
    if (j.src == NULL || !espix_draw_hw_reaches(j.src) || j.src->px == dst->px) {
        return false;
    }
    const espix_fmt_t f       = j.src->fmt;
    const bool        same    = j.to.w == j.from.w && j.to.h == j.from.h && (j.flags & ESPIX_DRAW_TURN) == 0;
    const bool        opaque  = f == ESPIX_FMT_RGB565 || f == ESPIX_FMT_XRGB8888;

    s.from = f;
    if (j.op == ESPIX_DRAW_BLEND && !(opaque && j.alpha == 255)) {
        if (!same || j.alpha == 0) {
            return j.alpha == 0;
        }
        if (f == ESPIX_FMT_A8) {
            s.alpha = (j.color >> 24) * j.alpha / 255;
            s.color = j.color & 0xFFFFFF;
        }
        s.engine = E_BLEND;
        return plan(dst, j.src, &s, &j.to, &j.from);
    }
    if (f == ESPIX_FMT_A8 || (f == ESPIX_FMT_INDEX8 && !same)) {
        return false;
    }
    if (!same) {
        return plan_scaled(dst, &j);
    }
    s.alpha  = 255;
    s.engine = (f == dst->fmt || (f == ESPIX_FMT_ARGB8888 && dst->fmt == ESPIX_FMT_XRGB8888)) ? E_COPY : E_CONVERT;
    return plan(dst, j.src, &s, &j.to, &j.from);
}

/*
 * One more of the kind just planned, straight into its chain: most of a list is such a run, a line of
 * text or a map of tiles. False where it needs the longer way: cut, scaled, or touching the others.
 */
static bool again(const espix_pic_t *dst, const espix_draw_t *j)
{
    plan_t *const p = s_plan;
    const int     i = p->nrects;
    if (i == 0 || i == RECTS) {
        return false;
    }
    step_t *const       last = &p->step[p->nsteps - 1];
    const espix_rect_t  to   = j->to;
    const uint32_t      px   = (uint32_t)to.w * to.h;
    const espix_pic_t  *src  = (last->engine == E_FILL || last->flat) ? NULL : j->src;

    if (last->engine == E_SCALE || to.w <= 0 || to.h <= 0 || to.x < 0 || to.y < 0 || to.x + to.w > dst->w || to.y + to.h > dst->h
        || p->px + px > PIXELS || (last->engine == E_FILL && last->px + px > FIELD_MAX)
        || (last->engine == E_BLEND && meet(&last->box, &to))) {
        return false;
    }
    if (src != NULL) {
        const espix_rect_t f = j->from;
        if (f.w != to.w || f.h != to.h || f.x < 0 || f.y < 0 || f.x + f.w > src->w || f.y + f.h > src->h) {
            return false;
        }
        describe(&p->d[D_IN][i], src, espix_fmt_bpp(last->from), f.x, f.y, f.w, f.h);
        p->from->y0 = MIN(p->from->y0, f.y), p->from->y1 = MAX(p->from->y1, f.y + f.h);
    } else if (last->flat) {
        describe(&p->d[D_IN][i], dst, 1, to.x, to.y, to.w, to.h);
    }
    describe(&p->d[D_OUT][i], dst, espix_fmt_bpp(last->to), to.x, to.y, to.w, to.h);
    link_to(&p->d[D_OUT][i - 1], &p->d[D_OUT][i]);
    if (last->engine != E_FILL) {
        link_to(&p->d[D_IN][i - 1], &p->d[D_IN][i]);
    }
    if (last->engine == E_BLEND) {
        describe(&p->d[D_UNDER][i], dst, espix_fmt_bpp(last->to), to.x, to.y, to.w, to.h);
        link_to(&p->d[D_UNDER][i - 1], &p->d[D_UNDER][i]);
    }
    last->n++;
    last->px += px;
    if (last->engine == E_FILL) {
        last->bw = last->px, last->bh = 1;
    }
    box_add(&last->box, &to);
    p->r[i] = to;
    p->nrects++;
    p->px += px;
    p->out.y0 = MIN(p->out.y0, to.y), p->out.y1 = MAX(p->out.y1, to.y + to.h);
    return true;
}

int espix_draw_hw(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    if (!espix_draw_hw_reaches(dst) || espix_fmt_bpp(dst->fmt) == 1 || esp_timer_get_time() < s_rest_us || !espix_dma2d_take(pdMS_TO_TICKS(2 * WAIT_MS))) {
        return 0;
    }
    const espix_draw_t *was  = NULL;        /* the last one planned */
    int                 done = 0;           /* those before the plan being made */
    bool                ok   = ready();

    if (ok) {
        plan_clear();
    }
    for (int i = 0; ok && i < n; i++) {
        const espix_draw_t *const j = &jobs[i];
        if (was != NULL && j->op == was->op && j->alpha == was->alpha && j->color == was->color && j->src == was->src
            && (j->flags & ESPIX_DRAW_TURN) == 0 && (was->flags & ESPIX_DRAW_TURN) == 0 && again(dst, j)) {
            continue;
        }
        const uint32_t before = s_plan->px, plans = s_plans;
        const bool     planned = plan_job(dst, j);
        if (s_plans != plans) {
            done = i;                       /* what was planned before it has been drawn */
        }
        if (!planned) {
            /* A fault loses the plan it was in; a job the hardware has not got ends the list with what there is. */
            ok   = !s_fault_now && flush();
            done = ok ? i : done;
            ok   = false;
            break;
        }
        was = (s_plan->px != before) ? j : was;
    }
    if (ok && flush()) {
        done = n;
    }
    espix_dma2d_give();
    return done;
}

const char *espix_display_accel_fault(void)
{
    static char line[sizeof(s_fault) + 32];

    snprintf(line, sizeof(line), "%u lists stopped, the last at %s", (unsigned)s_faults, s_fault);
    return (s_faults > 0) ? line : NULL;
}

#else

const char *espix_display_accel_fault(void)
{
    return NULL;
}

void espix_draw_hw_abort(void)
{
}

bool espix_draw_hw_reaches(const espix_pic_t *p)
{
    (void)p;
    return false;
}

int espix_draw_hw(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    (void)dst, (void)jobs, (void)n;
    return 0;
}

#endif
