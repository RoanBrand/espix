/* `display bench`: each drawing operation by the processor and by the hardware, and whether they agree. */
#include <stdio.h>
#include <stdlib.h>
#include <sys/param.h>

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "espix_draw.h"

#define W    640
#define H    480
#define SIDE 128        /* a buffer's alignment, and more than a cache line on every chip */
#define JOBS 60

static const struct {
    const char  *what;
    uint8_t      op, alpha;
    espix_fmt_t  to, from;
    int          zoom;          /* the source's size in quarters of the target's; 0: the same */
    uint8_t      turn;
} s_ops[] = {
    { "fill 565",           ESPIX_DRAW_FILL,  255, ESPIX_FMT_RGB565,   0,                  0, 0 },
    { "fill 565, half",     ESPIX_DRAW_FILL,  128, ESPIX_FMT_RGB565,   0,                  0, 0 },
    { "copy 565",           ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_RGB565,   0, 0 },
    { "copy 8888",          ESPIX_DRAW_COPY,  255, ESPIX_FMT_XRGB8888, ESPIX_FMT_XRGB8888, 0, 0 },
    { "copy 8888 to 565",   ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_XRGB8888, 0, 0 },
    { "copy 256 colours",   ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_INDEX8,   0, 0 },
    { "blend 256 colours",  ESPIX_DRAW_BLEND, 255, ESPIX_FMT_RGB565,   ESPIX_FMT_INDEX8,   0, 0 },
    { "blend 8888 on 565",  ESPIX_DRAW_BLEND, 255, ESPIX_FMT_RGB565,   ESPIX_FMT_ARGB8888, 0, 0 },
    { "blend 8888 on 8888", ESPIX_DRAW_BLEND, 255, ESPIX_FMT_XRGB8888, ESPIX_FMT_ARGB8888, 0, 0 },
    { "blend A8 on 565",    ESPIX_DRAW_BLEND, 255, ESPIX_FMT_RGB565,   ESPIX_FMT_A8,       0, 0 },
    { "scale 565 x2",       ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_RGB565,   2, 0 },
    { "mirror 565",         ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_RGB565,   0, ESPIX_DRAW_FLIP_X },
    { "turn 565 by 90",     ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_RGB565,   0, ESPIX_DRAW_TURN_90 },
    { "turn 565 by 270",    ESPIX_DRAW_COPY,  255, ESPIX_FMT_RGB565,   ESPIX_FMT_RGB565,   0, ESPIX_DRAW_TURN_270 },
};

/* A pixel's red, green, blue, and its alpha where it has one. */
static void split(const void *px, espix_fmt_t f, int i, int c[4])
{
    if (f == ESPIX_FMT_RGB565) {
        const uint16_t v = ((const uint16_t *)px)[i];
        c[0] = (v >> 11) * 8, c[1] = (v >> 5 & 63) * 4, c[2] = (v & 31) * 8, c[3] = 0;
    } else {
        const uint32_t v = ((const uint32_t *)px)[i];
        c[0] = v >> 16 & 255, c[1] = v >> 8 & 255, c[2] = v & 255, c[3] = (f == ESPIX_FMT_ARGB8888) ? v >> 24 : 0;
    }
}

static int worst(const void *a, const void *b, espix_fmt_t f)
{
    int most = 0;
    for (int i = 0; i < W * H; i++) {
        int c[4], d[4];
        split(a, f, i, c);
        split(b, f, i, d);
        for (int k = 0; k < 4; k++) {
            most = MAX(most, abs(c[k] - d[k]));
        }
    }
    return most;
}

/* Out of the cache, so each run starts as a frame does. */
static void cold(void *p)
{
    (void)esp_cache_msync(p, W * H * 4, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

/* What a user interface draws: a background, a picture, four panels half seen through, and sixty letters. */
static int frame(char *out, size_t len, uint32_t *src, uint32_t *a, uint32_t *b, espix_draw_t *j)
{
    const espix_pic_t pic = { .px = src, .w = W, .h = H, .stride = W, .fmt = ESPIX_FMT_RGB565 };
    const espix_pic_t ink = { .px = src, .w = W, .h = H, .stride = W, .fmt = ESPIX_FMT_A8 };
    const espix_pic_t ta = { .px = a, .w = W, .h = H, .stride = W, .fmt = ESPIX_FMT_RGB565 }, tb = { .px = b, .w = W, .h = H, .stride = W, .fmt = ESPIX_FMT_RGB565 };
    int64_t           us[2];
    int               n = 0;

    j[n++] = (espix_draw_t){ .op = ESPIX_DRAW_FILL, .alpha = 255, .color = 0xFF203040, .to = { 0, 0, W, H } };
    j[n++] = (espix_draw_t){ .op = ESPIX_DRAW_COPY, .alpha = 255, .src = &pic, .to = { 40, 40, W - 80, H - 80 }, .from = { 0, 0, W - 80, H - 80 } };
    for (int i = 0; i < 4; i++) {
        j[n++] = (espix_draw_t){ .op = ESPIX_DRAW_FILL, .alpha = 160, .color = 0xFFF0F0F8, .to = { 60 + i * 135, 80 + i * 30, 120, 220 } };
    }
    for (int i = 0; i < JOBS - 8; i++) {
        j[n++] = (espix_draw_t){
            .op = ESPIX_DRAW_BLEND, .alpha = 255, .color = 0xFF101018, .src = &ink,
            .to = { 66 + i % 4 * 135 + i / 4 % 8 * 13, 90 + i % 4 * 30 + i / 32 * 24, 12, 18 }, .from = { i * 13 % 600, i * 19 % 400, 12, 18 },
        };
    }
    for (int k = 0; k < 2; k++) {
        cold(src), cold(a), cold(b);
        const int64_t t0 = esp_timer_get_time();
        if (k == 0) {
            espix_draw_soft(&ta, j, n);
        } else if (espix_draw_hw(&tb, j, n) != n) {
            return snprintf(out, len, "\na frame of %d jobs in layers: %d us in software\n", n, (int)us[0]);
        }
        us[k] = esp_timer_get_time() - t0;
    }
    return snprintf(out, len, "\na frame of %d jobs in layers: %d us in software, %d us by the hardware, %d apart\n", n, (int)us[0], (int)us[1],
                    worst(a, b, ESPIX_FMT_RGB565));
}

size_t espix_display_bench(char *out, size_t len)
{
    static const int cell[] = { 16, 48, 0 };        /* 0: one job, the whole picture */
    uint32_t     *src = heap_caps_aligned_alloc(SIDE, W * H * 4, MALLOC_CAP_SPIRAM);
    uint32_t     *a = heap_caps_aligned_alloc(SIDE, W * H * 4, MALLOC_CAP_SPIRAM), *b = heap_caps_aligned_alloc(SIDE, W * H * 4, MALLOC_CAP_SPIRAM);
    espix_draw_t *j = heap_caps_malloc(sizeof(*j) * JOBS, MALLOC_CAP_SPIRAM);
    size_t        at = 0;

    if (src == NULL || a == NULL || b == NULL || j == NULL) {
        at += snprintf(out, len, "no memory\n");
        goto done;
    }
    at += snprintf(out, len, "%-20s %-10s %9s %9s %6s\n", "OPERATION", "JOBS", "SW Mpx/s", "HW Mpx/s", "DIFFER");
    for (size_t k = 0; k < sizeof(s_ops) / sizeof(s_ops[0]) && at < len; k++) {
        for (size_t z = 0; z < sizeof(cell) / sizeof(cell[0]) && at < len; z++) {
            const int         w = cell[z] ? cell[z] : H, h = cell[z] ? cell[z] : H, n = cell[z] ? JOBS : 1;
            const espix_pic_t from = { .px = src, .w = W, .h = H, .stride = W, .fmt = s_ops[k].from }, ta = { .px = a, .w = W, .h = H, .stride = W, .fmt = s_ops[k].to }, tb = { .px = b, .w = W, .h = H, .stride = W, .fmt = s_ops[k].to };
            char              jobs[16], hw[16] = "-", differ[16] = "-";

            for (int i = 0; i < W * H; i++) {
                src[i] = (uint32_t)i * 2654435761u;
                a[i] = b[i] = (uint32_t)i * 40503u * 7u;
            }
            for (int i = 0; i < n; i++) {
                const int fw = s_ops[k].zoom ? w * s_ops[k].zoom / 4 : w, fh = s_ops[k].zoom ? h * s_ops[k].zoom / 4 : h;
                j[i] = (espix_draw_t){
                    .op = s_ops[k].op, .alpha = s_ops[k].alpha, .flags = s_ops[k].turn, .color = 0xFF12C456, .src = &from,
                    .to = { i % (W / w) * w, i / (W / w) * h, w, h }, .from = { i * 37 % (W - fw + 1), i * 53 % (H - fh + 1), fw, fh },
                };
            }
            cold(src), cold(a), cold(b);
            const int64_t t0 = esp_timer_get_time();
            espix_draw_soft(&ta, j, n);
            const int64_t t1 = esp_timer_get_time();
            const bool    ok = espix_draw_hw(&tb, j, n) == n;
            const int64_t t2 = esp_timer_get_time();
            const double  px = (double)w * h * n;

            snprintf(jobs, sizeof(jobs), "%dx%dx%d", n, w, h);
            if (ok) {
                snprintf(hw, sizeof(hw), "%.1f", px / (double)(t2 - t1));
                snprintf(differ, sizeof(differ), "%d", worst(a, b, s_ops[k].to));
            }
            at += snprintf(out + at, len - at, "%-20s %-10s %9.1f %9s %6s\n", s_ops[k].what, jobs, px / (double)(t1 - t0), hw, differ);
        }
    }
    at += frame(out + at, len - at, src, a, b, j);
done:
    heap_caps_free(src);
    heap_caps_free(a);
    heap_caps_free(b);
    heap_caps_free(j);
    return MIN(at, len - 1);
}
