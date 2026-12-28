/*
 * Drawing lists by the processor (espix_draw.h). Built into the kernel and into libespix.
 *
 * What a user interface and a game draw most, on RGB565, has loops of its own. The rest goes through a line
 * of ARGB8888: one loop for each format in, and for each out.
 */
#include <stddef.h>
#include <string.h>
#include <sys/param.h>

#include "espix_draw.h"

#define SPAN 64

/* Not inlined: a loop gets the registers to itself, and what keeps a line on the stack does so only when it runs. */
#define OWN_FRAME __attribute__((noinline))

/* ------------------------------------------------------------------ */
/* Onto RGB565                                                         */
/* ------------------------------------------------------------------ */

/* A 565 colour with its green moved up, so one multiplication mixes all three. */
#define APART 0x07E0F81Fu

static inline uint32_t apart_of(uint32_t rgb)
{
    return (rgb >> 8 & 0xF800) | (rgb << 11 & 0x07E00000) | (rgb >> 3 & 0x1F);
}

static inline uint16_t to_565(uint32_t rgb)
{
    return (uint16_t)((rgb >> 8 & 0xF800) | (rgb >> 5 & 0x07E0) | (rgb >> 3 & 0x1F));
}

/* a of 255 of ink on what is there. */
static inline void mix_565(uint16_t *p, uint32_t ink, uint32_t a)
{
    const uint32_t old = (*p | (uint32_t)*p << 16) & APART;
    const uint32_t now = (old + ((ink - old) * ((a + 4) >> 3) >> 5)) & APART;

    *p = (uint16_t)(now | now >> 16);
}

/* ARGB8888 on 565; most of a sprite is solid or empty. Made twice, as an alpha of 255 saves a multiplication. */
static inline __attribute__((always_inline)) void over_565(uint16_t *p, const uint32_t *in, int n, const uint32_t alpha)
{
    for (; n > 0; n--, p++) {
        const uint32_t v = *in++;
        uint32_t       a = v >> 24;
        if (alpha != 255) {
            a = a * alpha / 255;
        }
        if (a >= 252) {
            *p = to_565(v);
        } else if (a >= 4) {
            mix_565(p, apart_of(v), a);
        }
    }
}

static void row_over_565(uint16_t *p, const uint32_t *in, int n, uint32_t alpha)
{
    if (alpha == 255) {
        over_565(p, in, n, 255);
    } else {
        over_565(p, in, n, alpha);
    }
}

/* A8 in one colour on 565: letters. */
static inline __attribute__((always_inline)) void ink_565(uint16_t *p, const uint8_t *in, int n, uint32_t rgb, const uint32_t alpha)
{
    const uint32_t ink = apart_of(rgb);
    const uint16_t solid = to_565(rgb);

    for (; n > 0; n--, p++) {
        uint32_t a = *in++;
        if (alpha != 255) {
            a = a * alpha / 255;
        }
        if (a >= 252) {
            *p = solid;
        } else if (a >= 4) {
            mix_565(p, ink, a);
        }
    }
}

static OWN_FRAME void row_ink_565(uint16_t *p, const uint8_t *in, int n, uint32_t rgb, uint32_t alpha)
{
    if (alpha == 255) {
        ink_565(p, in, n, rgb, 255);
    } else {
        ink_565(p, in, n, rgb, alpha);
    }
}

/* One colour at one alpha on 565. */
static OWN_FRAME void row_tint_565(uint16_t *p, int n, uint32_t rgb, uint32_t alpha)
{
    const uint32_t a = (alpha + 4) >> 3, ink = apart_of(rgb) * a, left = 32 - a;

    for (; n > 0; n--, p++) {
        const uint32_t now = (((*p | (uint32_t)*p << 16) & APART) * left + ink) >> 5 & APART;
        *p = (uint16_t)(now | now >> 16);
    }
}

static OWN_FRAME void row_565(uint16_t *p, const uint32_t *in, int n)
{
    for (; n > 0; n--) {
        *p++ = to_565(*in++);
    }
}

static OWN_FRAME void row_colors_565(uint16_t *p, const uint8_t *in, const uint32_t *colors, int n)
{
    for (; n > 0; n--) {
        *p++ = to_565(colors[*in++]);
    }
}

/* ------------------------------------------------------------------ */
/* Everything else, by the line                                        */
/* ------------------------------------------------------------------ */

/* n pixels from x on, in 65536ths of one, which are `apart` pixels from each other: 1 along a row, a row's length down it. */
static void line_get(uint32_t *out, const void *from, const espix_pic_t *s, uint32_t x, uint32_t step, int apart, int n, uint32_t color)
{
    const espix_fmt_t f = s->fmt;

    if (f == ESPIX_FMT_RGB565) {
        const uint16_t *p = from;
        for (int i = 0; i < n; i++, x += step) {
            const uint32_t v = p[(int)(x >> 16) * apart], r = v >> 11, g = (v >> 5) & 63, b = v & 31;
            out[i] = 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
        }
    } else if (f == ESPIX_FMT_A8) {
        const uint8_t *p = from;
        const uint32_t a = color >> 24, rgb = color & 0xFFFFFF;
        for (int i = 0; i < n; i++, x += step) {
            const uint32_t v = p[(int)(x >> 16) * apart];
            out[i] = ((a == 255) ? v : v * a / 255) << 24 | rgb;
        }
    } else if (f == ESPIX_FMT_INDEX8) {
        const uint8_t  *p = from;
        const uint32_t *colors = espix_pic_colors(s);
        for (int i = 0; i < n; i++, x += step) {
            out[i] = colors[p[(int)(x >> 16) * apart]];
        }
    } else {
        const uint32_t *p = from, set = (f == ESPIX_FMT_XRGB8888) ? 0xFF000000u : 0;
        for (int i = 0; i < n; i++, x += step) {
            out[i] = p[(int)(x >> 16) * apart] | set;
        }
    }
}

static void line_put(void *row, espix_fmt_t f, const uint32_t *in, int n)
{
    if (f == ESPIX_FMT_RGB565) {
        row_565(row, in, n);
    } else {
        memcpy(row, in, (size_t)n * 4);
    }
}

/* in over the row, by its alpha times alpha / 255. */
static void line_over(void *row, espix_fmt_t f, const uint32_t *in, int n, uint32_t alpha)
{
    if (f == ESPIX_FMT_RGB565) {
        row_over_565(row, in, n, alpha);
        return;
    }
    uint32_t *p = row;
    for (int i = 0; i < n; i++) {
        const uint32_t v = in[i];
        uint32_t       a = v >> 24;
        a = (alpha == 255) ? a : a * alpha / 255;
        if (a == 0) {
            continue;
        }
        const uint32_t under = (f == ESPIX_FMT_ARGB8888) ? p[i] >> 24 : 255;
        const uint32_t all   = a + under - a * under / 255;
        const uint32_t k     = (all == 255 && under == 255) ? a + (a >> 7) : a * 256 / all;    /* the share of in, of 256 */
        uint32_t       rb    = p[i] & 0xFF00FF, g = p[i] & 0xFF00;
        rb = (rb + (((v & 0xFF00FF) - rb) * k >> 8)) & 0xFF00FF;
        g  = (g + (((v & 0xFF00) - g) * k >> 8)) & 0xFF00;
        p[i] = all << 24 | rb | g;
    }
}

static inline void *at(const espix_pic_t *p, int x, int y)
{
    return (uint8_t *)p->px + ((ptrdiff_t)y * p->stride + x) * (ptrdiff_t)espix_fmt_bpp(p->fmt);
}

/* The rows drawn now: a list goes over the target in bands (espix_draw_soft). */
typedef struct {
    int top, end;
} band_t;

static void fill(const espix_pic_t *dst, const espix_rect_t *r, uint32_t color, band_t b)
{
    uint32_t v = color;

    if (dst->fmt == ESPIX_FMT_RGB565) {
        v = (color >> 8 & 0xF800) | (color >> 5 & 0x07E0) | (color >> 3 & 0x1F);
        v |= v << 16;
    }
    const int size = (int)espix_fmt_bpp(dst->fmt);
    for (int y = MAX(r->y, b.top); y < MIN(r->y + r->h, b.end); y++) {
        uint8_t *p = at(dst, r->x, y);
        size_t   n = (size_t)r->w * size;
        if (size == 1) {
            memset(p, (int)(dst->fmt == ESPIX_FMT_A8 ? color >> 24 : color & 255), n);
            continue;
        }
        if (((uintptr_t)p & 2) != 0) {
            *(uint16_t *)p = (uint16_t)v;
            p += 2, n -= 2;
        }
        for (; n >= 4; p += 4, n -= 4) {
            *(uint32_t *)p = v;
        }
        if (n != 0) {
            *(uint16_t *)p = (uint16_t)v;
        }
    }
}

/* The rows in the order that lets a picture be moved within itself. */
static void copy(const espix_pic_t *dst, const espix_draw_t *j, band_t b)
{
    const size_t n     = (size_t)j->to.w * espix_fmt_bpp(dst->fmt);
    const bool   up    = dst->px == j->src->px && j->to.y > j->from.y;
    const int    first = MAX(0, b.top - j->to.y), last = MIN(j->to.h, b.end - j->to.y) - 1;

    for (int i = first; i <= last; i++) {
        const int         y    = up ? last - (i - first) : i;
        void *const       to   = at(dst, j->to.x, j->to.y + y);
        const void *const from = at(j->src, j->from.x, j->from.y + y);
        /* memmove() goes a byte at a time on an S3. */
        if (dst->px == j->src->px) {
            memmove(to, from, n);
        } else {
            memcpy(to, from, n);
        }
    }
}

bool espix_draw_clip(const espix_pic_t *dst, espix_draw_t *j)
{
    espix_rect_t *t = &j->to, *f = &j->from;

    if (j->op == ESPIX_DRAW_FILL) {
        *f = *t;
    } else if (j->src == NULL) {
        return false;
    }
    if (t->w <= 0 || t->h <= 0 || f->w <= 0 || f->h <= 0) {
        return false;
    }
    if (t->w != f->w || t->h != f->h || (j->flags & ESPIX_DRAW_TURN) != 0) {
        /* All of its source, and what of the target there is (one(), below). */
        return f->x >= 0 && f->y >= 0 && f->x + f->w <= j->src->w && f->y + f->h <= j->src->h
            && t->x < dst->w && t->y < dst->h && t->x + t->w > 0 && t->y + t->h > 0;
    }
    const bool from  = j->op != ESPIX_DRAW_FILL;
    const int  left  = MAX(0, MAX(-t->x, from ? -f->x : 0)), top = MAX(0, MAX(-t->y, from ? -f->y : 0));
    const int  right = MIN(t->w, MIN(dst->w - t->x, from ? j->src->w - f->x : t->w));
    const int  below = MIN(t->h, MIN(dst->h - t->y, from ? j->src->h - f->y : t->h));
    t->x += left, f->x += left, t->y += top, f->y += top;
    t->w = f->w = right - left;
    t->h = f->h = below - top;
    return t->w > 0 && t->h > 0;
}

/* A colour at an alpha of its own. */
static OWN_FRAME void tint(const espix_pic_t *dst, const espix_rect_t *r, uint32_t rgb, uint32_t alpha, band_t b)
{
    const int top = MAX(r->y, b.top), end = MIN(r->y + r->h, b.end);
    uint32_t  line[SPAN];

    if (dst->fmt == ESPIX_FMT_RGB565) {
        for (int y = top; y < end; y++) {
            row_tint_565(at(dst, r->x, y), r->w, rgb, alpha);
        }
        return;
    }
    for (int i = 0; i < SPAN; i++) {
        line[i] = alpha << 24 | rgb;
    }
    for (int y = top; y < end; y++) {
        for (int x = 0; x < r->w; x += SPAN) {
            line_over(at(dst, r->x + x, y), dst->fmt, line, MIN(SPAN, r->w - x), 255);
        }
    }
}

/* A row onto 565 by a loop of its own; false where there is none. */
static bool row_to_565(uint16_t *to, const void *from, const espix_draw_t *j, bool over)
{
    const espix_fmt_t f = j->src->fmt;

    if (over && f == ESPIX_FMT_A8) {
        row_ink_565(to, from, j->to.w, j->color, (j->color >> 24) * j->alpha / 255);
    } else if (over && f == ESPIX_FMT_ARGB8888) {
        row_over_565(to, from, j->to.w, j->alpha);
    } else if (!over && (f == ESPIX_FMT_ARGB8888 || f == ESPIX_FMT_XRGB8888)) {
        row_565(to, from, j->to.w);
    } else if (!over && f == ESPIX_FMT_INDEX8) {
        row_colors_565(to, from, espix_pic_colors(j->src), j->to.w);
    } else {
        return false;
    }
    return true;
}

/* Any formats, turned and scaled: the source is walked in steps for one to the right in the target, and for one down. */
static OWN_FRAME void by_line(const espix_pic_t *dst, const espix_draw_t *j, bool over, band_t b)
{
    const espix_pic_t *const s     = j->src;
    const bool               swap  = (j->flags & ESPIX_DRAW_EXCHANGE) != 0, back = (j->flags & ESPIX_DRAW_FLIP_X) != 0;
    const uint32_t           right = (uint32_t)(((uint64_t)(swap ? j->from.h : j->from.w) << 16) / j->to.w);
    const uint32_t           down  = (uint32_t)(((uint64_t)(swap ? j->from.w : j->from.h) << 16) / j->to.h);
    const int                x0    = MAX(0, -j->to.x), x1 = MIN(j->to.w, dst->w - j->to.x);
    uint32_t                 line[SPAN];

    /* A turned source is read down its columns: in strips, so that its rows are still in the cache for the next one. */
    const int strip = swap ? SPAN / 2 : x1 - x0;

    for (int left = x0; left < x1; left += strip) {
        const int end = MIN(left + strip, x1);
        for (int y = MAX(0, b.top - j->to.y); y < MIN(j->to.h, b.end - j->to.y); y++) {
            const int   v  = (int)(((j->flags & ESPIX_DRAW_FLIP_Y) ? j->to.h - 1 - y : y) * (uint64_t)down >> 16);
            const void *in = swap ? at(s, j->from.x + v, j->from.y) : at(s, j->from.x, j->from.y + v);
            for (int x = left; x < end; x += SPAN) {
                const int      n   = MIN(SPAN, end - x);
                const uint32_t pos = (uint32_t)(back ? j->to.w - 1 - x : x) * right;
                void *const    out = at(dst, j->to.x + x, j->to.y + y);
                line_get(line, in, s, pos, back ? 0u - right : right, swap ? s->stride : 1, n, j->color);
                if (over) {
                    line_over(out, dst->fmt, line, n, j->alpha);
                } else {
                    line_put(out, dst->fmt, line, n);
                }
            }
        }
    }
}

static void one(const espix_pic_t *dst, espix_draw_t j, band_t b)
{
    if (j.to.y >= b.end || j.to.y + j.to.h <= b.top || !espix_draw_clip(dst, &j)) {
        return;
    }
    if (j.op == ESPIX_DRAW_FILL) {
        const uint32_t a = (j.color >> 24) * j.alpha / 255;
        if (a == 255) {
            fill(dst, &j.to, j.color, b);
        } else if (espix_fmt_bpp(dst->fmt) > 1) {
            tint(dst, &j.to, j.color & 0xFFFFFF, a, b);
        }
        return;
    }
    const espix_fmt_t from = j.src->fmt, to = dst->fmt;
    const bool        over = j.op == ESPIX_DRAW_BLEND && (j.alpha < 255 || from == ESPIX_FMT_ARGB8888 || espix_fmt_bpp(from) == 1);
    const bool        same = (j.flags & ESPIX_DRAW_TURN) == 0 && j.to.w == j.from.w && j.to.h == j.from.h;

    if (same && !over && (from == to || (from == ESPIX_FMT_ARGB8888 && to == ESPIX_FMT_XRGB8888))) {
        copy(dst, &j, b);
        return;
    }
    if (espix_fmt_bpp(to) == 1) {
        return;
    }
    /* Rows as wide as their source's, also where there are more of them or fewer. */
    const bool     rows = (j.flags & ESPIX_DRAW_TURN) == 0 && j.to.w == j.from.w && j.to.x >= 0 && j.to.x + j.to.w <= dst->w && j.src->px != dst->px;
    const uint32_t down = (uint32_t)(((uint64_t)j.from.h << 16) / j.to.h);
    int            y    = MAX(MAX(j.to.y, 0), b.top);

    for (; rows && y < MIN(j.to.y + j.to.h, b.end); y++) {
        void *const       row = at(dst, j.to.x, y);
        const void *const in  = at(j.src, j.from.x, j.from.y + (int)((uint64_t)(y - j.to.y) * down >> 16));
        if (!over && from == to) {
            memcpy(row, in, (size_t)j.to.w * espix_fmt_bpp(to));
        } else if (to != ESPIX_FMT_RGB565 || !row_to_565(row, in, &j, over)) {
            break;
        }
    }
    b.top = y;
    by_line(dst, &j, over, b);
}

/* What of the target a band covers: it stays in the S3's 32 KB data cache, with its sources beside it. */
#define BAND_BYTES (12 * 1024)

/*
 * Jobs that lie on each other are done a band at a time: what is drawn over then is still in the cache, and
 * a pixel goes to PSRAM once. The rows of a band, or all of them where the list has no layers.
 */
static int band_rows(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    int     x0 = dst->w, y0 = dst->h, x1 = 0, y1 = 0;
    int64_t sum = 0;

    for (int i = 0; i < n; i++) {
        const espix_rect_t *const t = &jobs[i].to;
        const int l = MAX(t->x, 0), u = MAX(t->y, 0), r = MIN(t->x + t->w, dst->w), d = MIN(t->y + t->h, dst->h);
        if (jobs[i].op != ESPIX_DRAW_FILL && (jobs[i].src == NULL || jobs[i].src->px == dst->px)) {
            return dst->h;              /* a move within the picture has its own order */
        }
        if (l < r && u < d) {
            sum += (int64_t)(r - l) * (d - u);
            x0 = MIN(x0, l), y0 = MIN(y0, u), x1 = MAX(x1, r), y1 = MAX(y1, d);
        }
    }
    const int64_t box = (int64_t)(x1 - x0) * (y1 - y0);

    return (x1 > x0 && sum > box + box / 4) ? MAX(1, BAND_BYTES / ((x1 - x0) * (int)espix_fmt_bpp(dst->fmt))) : dst->h;
}

void espix_draw_soft(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    const int rows = (n > 1) ? band_rows(dst, jobs, n) : dst->h;

    for (int y = 0; y < dst->h; y += rows) {
        for (int i = 0; i < n; i++) {
            one(dst, jobs[i], (band_t){ y, MIN(y + rows, dst->h) });
        }
    }
}
