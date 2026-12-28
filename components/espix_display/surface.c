/* Surfaces: pixels of a window or an app, without the canvas's bookkeeping. */
#include <stdlib.h>

#include "esp_heap_caps.h"

#include "espix_pixels.h"

static espix_surface_t *surface_new(int w, int h, espix_fmt_t fmt, size_t align)
{
    if (w <= 0 || h <= 0) {
        return NULL;
    }

    espix_surface_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }

    const size_t bytes = (size_t)w * h * espix_fmt_bpp(fmt);
    s->px = (align == 0) ? espix_px_alloc(bytes)
                         : heap_caps_aligned_calloc(align, 1, (bytes + align - 1) & ~(align - 1),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s->px == NULL) {
        free(s);
        return NULL;
    }

    s->lock = xSemaphoreCreateMutex();
    if (s->lock == NULL) {
        heap_caps_free(s->px);
        free(s);
        return NULL;
    }

    s->w = w;
    s->h = h;
    s->stride = w;
    s->fmt = fmt;
    s->refs = 1;
    return s;
}

espix_surface_t *espix_surface_new(int w, int h)
{
    return surface_new(w, h, ESPIX_FMT_RGB565, 0);
}

espix_surface_t *espix_surface_new_aligned(int w, int h, size_t align)
{
    return (align >= ESPIX_PX_ALIGN && (align & (align - 1)) == 0)
         ? surface_new(w, h, ESPIX_FMT_RGB565, align) : NULL;
}

espix_surface_t *espix_surface_new_fmt(int w, int h, espix_fmt_t fmt)
{
    return surface_new(w, h, fmt, 0);
}

espix_surface_t *espix_surface_new_aligned_fmt(int w, int h, espix_fmt_t fmt, size_t align)
{
    return (align >= ESPIX_PX_ALIGN && (align & (align - 1)) == 0) ? surface_new(w, h, fmt, align) : NULL;
}

espix_surface_t *espix_surface_ref(espix_surface_t *s)
{
    if (s != NULL) {
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    }
    return s;
}

void espix_surface_free(espix_surface_t *s)
{
    if (s == NULL || __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    if (s->lock != NULL) {
        vSemaphoreDelete(s->lock);
    }
    heap_caps_free(s->px);
    free(s);
}

int         espix_surface_width(const espix_surface_t *s)  { return s->w; }
int         espix_surface_height(const espix_surface_t *s) { return s->h; }
espix_px_t *espix_surface_pixels(espix_surface_t *s)       { return s->px; }
uint8_t    *espix_surface_bytes(espix_surface_t *s)        { return (uint8_t *)s->px; }
espix_fmt_t espix_surface_format(const espix_surface_t *s) { return s->fmt; }

void espix_surface_lock(espix_surface_t *s)   { xSemaphoreTake(s->lock, portMAX_DELAY); }
void espix_surface_unlock(espix_surface_t *s) { xSemaphoreGive(s->lock); }

void espix_surface_fill(espix_surface_t *s, espix_rect_t r, espix_px_t px)
{
    espix_px_fill(s->px, s->w, s->h, s->stride, r, px);
}

void espix_surface_blit(espix_surface_t *s, int dst_x, int dst_y,
                        const espix_px_t *src, int src_w, int src_h,
                        int src_stride)
{
    espix_px_blit(s->px, s->w, s->h, s->stride, dst_x, dst_y, src, 0, 0, src_w,
            src_h, src_stride, src_h);
}

esp_err_t espix_surface_scale(espix_surface_t *dst, const espix_surface_t *src)
{
    if (dst == NULL || src == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (dst->w <= 0 || dst->h <= 0 || src->w <= 0 || src->h <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const espix_pic_t to = { .px = dst->px, .w = dst->w, .h = dst->h, .stride = dst->stride, .fmt = dst->fmt };
    espix_px_scale(&to, src);
    return ESP_OK;
}

void espix_surface_outline(espix_surface_t *s, espix_rect_t r, espix_px_t px)
{
    espix_px_outline(s->px, s->w, s->h, s->stride, r, px);
}

void espix_surface_text(espix_surface_t *s, int x, int y, const char *str,
                        espix_px_t fg, espix_px_t bg)
{
    espix_px_text(s->px, s->w, s->h, s->stride, x, y, str, fg, bg);
}
