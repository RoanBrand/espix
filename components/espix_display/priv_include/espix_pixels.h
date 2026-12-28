/*
 * What canvases and surfaces share: their buffers and the basic drawing on 565 pixels (pixels.c).
 */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "espix_display.h"
#include "espix_draw.h"

/*
 * A surface is the same pixels without the backend's bookkeeping: no name, no
 * damage list. The stride is carried separately even though it is the width
 * today, because every accelerator wants it as its own argument and pretending
 * otherwise is how a padded buffer becomes a rewrite later.
 */
struct espix_surface {
    int               w, h, stride;
    espix_fmt_t       fmt;
    espix_px_t       *px;
    SemaphoreHandle_t lock;
    uint32_t          refs;       /* its owner's, and a window's that shows it (espix_gfx_attach) */
};

/* A buffer's alignment, and its size's: whole cache lines, as the drawing hardware writes them. */
#define ESPIX_PX_ALIGN 128

/* PSRAM first, internal RAM where there is none; heap_caps_free() it. */
void *espix_px_alloc(size_t bytes);

/* r cut to w x h; empty (w or h <= 0) when it is outside. */
espix_rect_t espix_rect_clip(espix_rect_t r, int w, int h);

espix_pic_t espix_pic_565(espix_px_t *px, int w, int h, int stride);

/* On w x h pixels with rows of stride; what falls outside is left out. src_ph is the source picture's height. */
void espix_px_fill(espix_px_t *px, int w, int h, int stride, espix_rect_t r, espix_px_t v);
void espix_px_blit(espix_px_t *px, int w, int h, int stride, int dst_x, int dst_y, const espix_px_t *src, int src_x, int src_y,
                   int src_w, int src_h, int src_stride, int src_ph);
void espix_px_outline(espix_px_t *px, int w, int h, int stride, espix_rect_t r, espix_px_t v);
/* Text is glyph work, not a copy: font8x8, by the processor. */
void espix_px_text(espix_px_t *px, int w, int h, int stride, int x, int y, const char *s, espix_px_t fg, espix_px_t bg);

/* All of s over all of a picture: smoothly by the PPA, by the nearest pixel in software. */
void espix_px_scale(const espix_pic_t *to, const espix_surface_t *s);
