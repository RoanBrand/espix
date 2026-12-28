/* Buffers of pixels, and the basic drawing on them that canvases and surfaces share. */
#include "esp_heap_caps.h"

#include "espix_pixels.h"

/* The font table in font8x8.c. Bit 0 of a row byte is the leftmost pixel. */
extern const unsigned char espix_font8x8[128][8];

void *espix_px_alloc(size_t bytes)
{
    bytes = (bytes + ESPIX_PX_ALIGN - 1) & ~(size_t)(ESPIX_PX_ALIGN - 1);

    void *p = heap_caps_aligned_alloc(ESPIX_PX_ALIGN, bytes,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_aligned_alloc(ESPIX_PX_ALIGN, bytes,
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

espix_rect_t espix_rect_clip(espix_rect_t r, int w, int h)
{
    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w > w ? w : r.x + r.w;
    int y1 = r.y + r.h > h ? h : r.y + r.h;
    return (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

espix_pic_t espix_pic_565(espix_px_t *px, int w, int h, int stride)
{
    return (espix_pic_t){ .px = px, .w = w, .h = h, .stride = stride, .fmt = ESPIX_FMT_RGB565 };
}

static uint32_t argb_of(espix_px_t v)
{
    const uint32_t r = v >> 11, g = (v >> 5) & 63, b = v & 31;

    return 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

void espix_px_fill(espix_px_t *px, int w, int h, int stride, espix_rect_t r, espix_px_t v)
{
    const espix_pic_t  to  = espix_pic_565(px, w, h, stride);
    const espix_draw_t job = { .op = ESPIX_DRAW_FILL, .alpha = 255, .color = argb_of(v), .to = r };

    (void)espix_draw(&to, &job, 1);
}

void espix_px_blit(espix_px_t *px, int w, int h, int stride, int dst_x, int dst_y,
                    const espix_px_t *src, int src_x, int src_y, int src_w, int src_h, int src_stride, int src_ph)
{
    const espix_pic_t  from = espix_pic_565((espix_px_t *)src, src_stride, src_ph, src_stride), to = espix_pic_565(px, w, h, stride);
    const espix_draw_t job  = {
        .op = ESPIX_DRAW_COPY, .alpha = 255, .src = &from,
        .to = { dst_x, dst_y, src_w, src_h }, .from = { src_x, src_y, src_w, src_h },
    };

    (void)espix_draw(&to, &job, 1);
}

void espix_px_text(espix_px_t *px, int w, int h, int stride, int x, int y,
                    const char *s, espix_px_t fg, espix_px_t bg)
{
    for (; *s != '\0'; s++, x += 8) {
        unsigned ch = (unsigned char)*s;
        if (ch > 127) {
            ch = '?';
        }
        const unsigned char *glyph = espix_font8x8[ch];
        for (int row = 0; row < 8; row++) {
            const int cy = y + row;
            if (cy < 0 || cy >= h) {
                continue;
            }
            for (int col = 0; col < 8; col++) {
                const int cx = x + col;
                if (cx < 0 || cx >= w) {
                    continue;
                }
                px[(size_t)cy * stride + cx] =
                    (glyph[row] & (1u << col)) ? fg : bg;
            }
        }
    }
}

void espix_px_outline(espix_px_t *px, int w, int h, int stride, espix_rect_t r,
                       espix_px_t v)
{
    espix_px_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y, r.w, 1 }, v);
    espix_px_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y + r.h - 1, r.w, 1 }, v);
    espix_px_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y, 1, r.h }, v);
    espix_px_fill(px, w, h, stride, (espix_rect_t){ r.x + r.w - 1, r.y, 1, r.h }, v);
}

bool espix_display_accel_fill(espix_px_t *px, int w, int h, espix_rect_t r, espix_px_t v)
{
    const espix_pic_t  to  = espix_pic_565(px, w, h, w);
    const espix_draw_t job = { .op = ESPIX_DRAW_FILL, .alpha = 255, .color = argb_of(v), .to = r };

    return px != NULL && espix_draw_hw_reaches(&to) && espix_draw_hw(&to, &job, 1) == 1;
}

void espix_px_scale(const espix_pic_t *to, const espix_surface_t *s)
{
    const espix_pic_t  from = { .px = s->px, .w = s->w, .h = s->h, .stride = s->stride, .fmt = s->fmt };
    const espix_draw_t job  = { .op = ESPIX_DRAW_COPY, .alpha = 255, .src = &from, .to = { 0, 0, to->w, to->h }, .from = { 0, 0, s->w, s->h } };

    (void)espix_draw(to, &job, 1);
}
