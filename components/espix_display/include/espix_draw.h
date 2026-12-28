/*
 * Drawing by the list: fills, copies and blends between pictures, in order. For the kernel and for
 * apps, which call espix_draw() and need not know what draws.
 *
 * It adds up what a list takes the processor and what it takes the hardware, and gives it to the
 * quicker. The hardware is the S31's 2D-DMA and PPA, which follow chains of rectangles: one costs
 * 2 to 6 us and its pixels, and a list 75 more. So the shortest lists are the processor's, and on a
 * chip without the hardware all of them. The two agree within two steps of a colour, except in how
 * they scale: the PPA smoothly, the processor by the nearest pixel.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "espix_display.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void       *px;
    int         w, h;
    int         stride;         /* a row's length in memory, in pixels */
    espix_fmt_t fmt;
    const struct espix_gfx_surface *surface;    /* an app's: whose pixels these are; NULL for its own memory */
} espix_pic_t;

/* An INDEX8 picture's 256 colours, 0xAARRGGBB: write them as its pixels. */
static inline uint32_t *espix_pic_colors(const espix_pic_t *p)
{
    return (uint32_t *)(void *)((uint8_t *)p->px + (((size_t)p->stride * p->h + 3) & ~(size_t)3));
}

typedef enum {
    ESPIX_DRAW_FILL,        /* color, blended where its alpha is not 255 */
    ESPIX_DRAW_COPY,        /* src as it is, converted to the target's format */
    ESPIX_DRAW_BLEND,       /* src over the target, by its alpha; an A8 one in color */
} espix_draw_op_t;

/* A source mirrored or turned on its way: exchanged first, then flipped, as it lies in the target. */
#define ESPIX_DRAW_FLIP_X   0x1
#define ESPIX_DRAW_FLIP_Y   0x2
#define ESPIX_DRAW_EXCHANGE 0x4     /* x for y */
#define ESPIX_DRAW_TURN     0x7     /* any of them */
#define ESPIX_DRAW_TURN_90  (ESPIX_DRAW_EXCHANGE | ESPIX_DRAW_FLIP_X)    /* clockwise */
#define ESPIX_DRAW_TURN_180 (ESPIX_DRAW_FLIP_X | ESPIX_DRAW_FLIP_Y)
#define ESPIX_DRAW_TURN_270 (ESPIX_DRAW_EXCHANGE | ESPIX_DRAW_FLIP_Y)
/* Scaled by the nearest pixel, as pixel art wants it, and so in software: the hardware smooths. */
#define ESPIX_DRAW_NEAREST  0x8

typedef struct {
    uint8_t            op;
    uint8_t            alpha;       /* of the whole job, times its own: 255 is all */
    uint8_t            flags;
    uint32_t           color;       /* 0xAARRGGBB */
    const espix_pic_t *src;
    espix_rect_t       to, from;    /* scaled where their sizes differ */
} espix_draw_t;

/*
 * True: the hardware did some of it. The target is RGB565 or one of the 8888s; an A8 or INDEX8 one
 * takes only whole fills, whose alpha or last byte it gets, and copies of its own format.
 */
bool espix_draw(const espix_pic_t *dst, const espix_draw_t *jobs, int n);

/* What espix_draw() is made of. */
void espix_draw_soft(const espix_pic_t *dst, const espix_draw_t *jobs, int n);

/* How many of them it did, from the first on; the next one is for software. In an app it is the call into the kernel. */
int espix_draw_hw(const espix_pic_t *dst, const espix_draw_t *jobs, int n);

/* Pixels the hardware can get at. */
bool espix_draw_hw_reaches(const espix_pic_t *p);

/* A plain job cut to both its pictures, one scaled or turned left as it is; false when nothing is left. */
bool espix_draw_clip(const espix_pic_t *dst, espix_draw_t *job);

#ifdef __cplusplus
}
#endif
