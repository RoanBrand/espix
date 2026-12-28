/*
 * espix_draw.h, checked: random lists of every sort against a plain model of what each should make,
 * by the processor and by whatever espix_draw() picks. Then a list with more surfaces than one call
 * takes, and `draw spin`, which draws until it is killed.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "espix_draw.h"
#include "espix_gfx.h"

#define W 240
#define H 160
#define JOBS 90
#define PICS 20

static uint32_t s_seed = 1;

static int rnd(int n)
{
    s_seed = s_seed * 1103515245u + 12345u;
    return (int)((s_seed >> 8) % (uint32_t)n);
}

/* a, r, g, b */
static void get(const espix_pic_t *p, int x, int y, uint32_t color, int c[4])
{
    const int i = y * p->stride + x;
    if (p->fmt == ESPIX_FMT_RGB565) {
        const uint16_t v = ((const uint16_t *)p->px)[i];
        c[0] = 255, c[1] = (v >> 11) * 255 / 31, c[2] = (v >> 5 & 63) * 255 / 63, c[3] = (v & 31) * 255 / 31;
    } else if (p->fmt == ESPIX_FMT_A8) {
        c[0] = ((const uint8_t *)p->px)[i] * (int)(color >> 24) / 255, c[1] = color >> 16 & 255, c[2] = color >> 8 & 255, c[3] = color & 255;
    } else {
        const uint32_t v = (p->fmt == ESPIX_FMT_INDEX8) ? espix_pic_colors(p)[((const uint8_t *)p->px)[i]] : ((const uint32_t *)p->px)[i];
        c[0] = (p->fmt == ESPIX_FMT_XRGB8888) ? 255 : v >> 24, c[1] = v >> 16 & 255, c[2] = v >> 8 & 255, c[3] = v & 255;
    }
}

static void put(const espix_pic_t *p, int x, int y, const int c[4])
{
    const int i = y * p->stride + x;
    if (p->fmt == ESPIX_FMT_RGB565) {
        ((uint16_t *)p->px)[i] = (uint16_t)((c[1] >> 3) << 11 | (c[2] >> 2) << 5 | c[3] >> 3);
    } else {
        ((uint32_t *)p->px)[i] = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | (uint32_t)c[3];
    }
}

/* One job, the slow and obvious way. */
static void model(const espix_pic_t *to, const espix_draw_t *j)
{
    for (int y = 0; y < j->to.h; y++) {
        for (int x = 0; x < j->to.w; x++) {
            const int tx = j->to.x + x, ty = j->to.y + y;
            int       u = (j->flags & ESPIX_DRAW_FLIP_X) ? j->to.w - 1 - x : x, v = (j->flags & ESPIX_DRAW_FLIP_Y) ? j->to.h - 1 - y : y;
            int       c[4], b[4];
            if (tx < 0 || ty < 0 || tx >= to->w || ty >= to->h) {
                continue;
            }
            if (j->op == ESPIX_DRAW_FILL) {
                c[0] = j->color >> 24, c[1] = j->color >> 16 & 255, c[2] = j->color >> 8 & 255, c[3] = j->color & 255;
            } else {
                const bool swap = (j->flags & ESPIX_DRAW_EXCHANGE) != 0;
                u = u * (((swap ? j->from.h : j->from.w) << 16) / j->to.w) >> 16;
                v = v * (((swap ? j->from.w : j->from.h) << 16) / j->to.h) >> 16;
                if (swap) {
                    const int t = u;
                    u = v, v = t;
                }
                const int sx = j->from.x + u, sy = j->from.y + v;
                if (sx < 0 || sy < 0 || sx >= j->src->w || sy >= j->src->h) {
                    continue;
                }
                get(j->src, sx, sy, j->color, c);
            }
            if (j->op != ESPIX_DRAW_COPY) {
                const int a = c[0] * j->alpha / 255;
                get(to, tx, ty, 0, b);
                for (int k = 1; k < 4; k++) {
                    c[k] = (c[k] * a + b[k] * (255 - a)) / 255;
                }
                c[0] = 255;
            }
            put(to, tx, ty, c);
        }
    }
}

static int apart(const espix_pic_t *a, const espix_pic_t *b)
{
    int most = 0;
    for (int y = 0; y < a->h; y++) {
        for (int x = 0; x < a->w; x++) {
            int c[4], d[4];
            get(a, x, y, 0, c);
            get(b, x, y, 0, d);
            for (int k = 1; k < 4; k++) {
                const int e = abs(c[k] - d[k]);
                most = (e > most) ? e : most;
            }
        }
    }
    return most;
}

/* A list whose jobs lie anywhere, over each other and past the edges. */
static void list(espix_draw_t *j, int n, const espix_pic_t *src, int nsrc)
{
    static const uint8_t turns[] = { 0, 0, 0, 0, ESPIX_DRAW_FLIP_X, ESPIX_DRAW_FLIP_Y, ESPIX_DRAW_TURN_90, ESPIX_DRAW_TURN_180, ESPIX_DRAW_TURN_270 };
    int                  op = 0, alpha = 255, at = 0;

    for (int i = 0; i < n; i++) {
        if (i == 0 || rnd(6) == 0) {    /* runs of one sort, as lists are */
            op = rnd(3), alpha = rnd(2) ? 255 : rnd(256), at = rnd(nsrc);
        }
        const int w = 1 + rnd(60), h = 1 + rnd(40);
        j[i] = (espix_draw_t){
            .op = op, .alpha = (op == ESPIX_DRAW_COPY) ? 255 : alpha, .color = (rnd(3) ? 0xFF000000u : (uint32_t)rnd(256) << 24) | (uint32_t)rnd(1 << 24),
            .to = { rnd(W + 40) - 30, rnd(H + 40) - 30, w, h },
        };
        if (op != ESPIX_DRAW_FILL) {
            j[i].src  = &src[at];
            j[i].flags = turns[rnd(sizeof(turns))];
            const bool swap = (j[i].flags & ESPIX_DRAW_EXCHANGE) != 0;
            j[i].from = (espix_rect_t){ rnd(W - 60), rnd(H - 60), swap ? h : w, swap ? w : h };
            if (rnd(4) == 0) {
                /* Higher or lower, and now and then wider too: by the nearest pixel, which has one right answer. */
                j[i].flags |= ESPIX_DRAW_NEAREST;
                j[i].from.h = 1 + rnd(60);
                j[i].from.w = rnd(3) ? j[i].from.w : 1 + rnd(60);
            }
        }
    }
}

static espix_gfx_surface_t *made(espix_fmt_t fmt, espix_pic_t *pic)
{
    espix_gfx_surface_t *s = espix_gfx_surface_new_fmt(W, H, fmt);
    if (s != NULL) {
        *pic = espix_gfx_surface_pic(s);
        for (int i = 0; i < (int)espix_fmt_size(fmt, W, H); i++) {
            ((uint8_t *)pic->px)[i] = (uint8_t)rnd(256);
        }
    }
    return s;
}

int cmd_draw(bool spin)
{
    static espix_draw_t         jobs[JOBS];
    static espix_pic_t          src[PICS];
    static espix_gfx_surface_t *held[PICS];
    static const espix_fmt_t    fmts[] = { ESPIX_FMT_RGB565, ESPIX_FMT_ARGB8888, ESPIX_FMT_A8, ESPIX_FMT_INDEX8, ESPIX_FMT_XRGB8888 };
    int                         fails = 0;

    for (int i = 0; i < PICS; i++) {
        if ((held[i] = made(fmts[i % 5], &src[i])) == NULL) {
            printf("draw: %d surfaces, then none\n", i);
            return 1;
        }
    }
    for (int f = 0; f < 2; f++) {
        const espix_fmt_t    fmt = f ? ESPIX_FMT_XRGB8888 : ESPIX_FMT_RGB565;
        espix_pic_t          pic[3];
        espix_gfx_surface_t *s[3];
        int                  worst[2] = { 0, 0 }, hard = 0;

        for (int i = 0; i < 3; i++) {
            if ((s[i] = made(fmt, &pic[i])) == NULL) {
                printf("draw: no surface\n");
                return 1;
            }
        }
        if (spin) {
            printf("draw: spinning\n");
            fflush(stdout);
            for (;;) {
                list(jobs, JOBS, src, PICS);
                espix_draw(&pic[0], jobs, JOBS);
            }
        }
        for (int round = 0; round < 12; round++) {
            for (int i = 1; i < 3; i++) {
                memcpy(pic[i].px, pic[0].px, W * H * espix_fmt_bpp(fmt));
            }
            list(jobs, JOBS, src, (round % 2) ? PICS : 5);
            for (int i = 0; i < JOBS; i++) {
                model(&pic[0], &jobs[i]);
            }
            espix_draw_soft(&pic[1], jobs, JOBS);
            hard += espix_draw(&pic[2], jobs, JOBS);
            for (int i = 0; i < 2; i++) {
                const int e = apart(&pic[0], &pic[i + 1]);
                worst[i] = (e > worst[i]) ? e : worst[i];
            }
        }
        /* Each blend over another may add a step of 8, and a pixel has a few on it. */
        const bool ok = worst[0] <= 48 && worst[1] <= 48;
        printf("draw: on %s: processor within %d, chosen within %d, %d of 12 by hardware: %s\n", f ? "8888" : "565", worst[0], worst[1], hard,
               ok ? "ok" : "WRONG");
        fails += !ok;
        for (int i = 0; i < 3; i++) {
            espix_gfx_surface_free(s[i]);
        }
    }
    for (int i = 0; i < PICS; i++) {
        espix_gfx_surface_free(held[i]);
    }
    printf("draw: %s\n", fails ? "failed" : "ok");
    return fails;
}
