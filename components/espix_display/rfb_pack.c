/*
 * Tight and ZRLE (rfb_pack.h). Tight is as TigerVNC and noVNC read it, there being no RFC of it; ZRLE is
 * RFC 6143's 7.7.6.
 */
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "esp_heap_caps.h"

#include "rfb_pack.h"

#define SLOTS 512
#define SEEN  (1u << 31)

struct rfb_packer {
    espix_flate_t flate;
    /* The palette being made. */
    espix_px_t    color[256];
    uint32_t      slot[SLOTS];                  /* SEEN | a colour << 8 | its number */
    uint32_t      was;                          /* the slot of the pixel before */
    int           ncolors, runs;
    uint8_t       idx[RFB_PIECE_W * RFB_PIECE_H];   /* a piece's pixels as numbers in it, a tile's for ZRLE */
    bool          begun[2];                     /* Tight's stream and ZRLE's: the first two bytes have gone */
    uint8_t      *raw;                          /* a piece before it is deflated, in PSRAM */
};

rfb_packer_t *rfb_packer_new(void)
{
    rfb_packer_t *k = heap_caps_calloc(1, sizeof(*k), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    if (k == NULL) {
        k = heap_caps_calloc(1, sizeof(*k), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (k != NULL && (k->raw = heap_caps_malloc(RFB_PACK_RAW, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) == NULL) {
        heap_caps_free(k);
        k = NULL;
    }
    if (k != NULL) {
        espix_flate_init(&k->flate);
    }
    return k;
}

void rfb_packer_free(rfb_packer_t *k)
{
    if (k != NULL) {
        heap_caps_free(k->raw);
        heap_caps_free(k);
    }
}

const espix_px_t *rfb_take(espix_px_t *tile, const rfb_src_t *s, int x, int y, int w, int h)
{
    for (int i = 0; i < h; i++) {
        memcpy(tile + (size_t)i * w, s->px + (size_t)(y + i) * s->stride + x, (size_t)w * sizeof(espix_px_t));
    }
    if (s->ov != NULL) {
        espix_cursor_draw(s->ov, tile, w, x, y, w, h);
    }
    return tile;
}

/* ------------------------------------------------------------------ */
/* Palettes                                                            */
/* ------------------------------------------------------------------ */

static void palette_begin(rfb_packer_t *k)
{
    memset(k->slot, 0, sizeof(k->slot));
    k->was = 0;
    k->ncolors = k->runs = 0;
}

/* How many of n pixels from px on are c, in fours: most of a desktop is long runs. */
static inline __attribute__((always_inline)) int run_fours(const espix_px_t *px, int n, espix_px_t c)
{
    typedef uint32_t __attribute__((may_alias)) two_t;
    const uint32_t both = c | (uint32_t)c << 16;
    int            i = 0;

    if (((uintptr_t)px & 3) == 0) {
        while (i + 4 <= n && ((const two_t *)(px + i))[0] == both && ((const two_t *)(px + i))[1] == both) {
            i += 4;
        }
    }
    return i;
}

/* Pixels as numbers in the palette, which takes in the colours it has not got; false once those are more than max. */
static bool palette_add(rfb_packer_t *k, uint8_t *out, const espix_px_t *px, int n, int max)
{
    uint32_t was  = k->was;
    int      runs = k->runs;

    for (int x = 0; x < n; x++) {
        const uint32_t c = px[x] | SEEN >> 8;
        if (was >> 8 != c) {
            uint32_t h = (c * 0x9E37u >> 7) & (SLOTS - 1);
            while ((was = k->slot[h]) != 0 && was >> 8 != c) {
                h = (h + 1) & (SLOTS - 1);
            }
            if (was == 0) {
                if (k->ncolors == max) {
                    return false;
                }
                k->color[k->ncolors] = px[x];
                k->slot[h] = was = c << 8 | (uint32_t)k->ncolors++;
            }
            runs++;
        } else if ((x & 15) == 0) {                 /* not at every pixel: a game's runs are short */
            const int same = run_fours(px + x, n - x, px[x]);
            if (same > 0) {
                memset(out + x, (int)(was & 0xFF), (size_t)same);
                x += same - 1;
                continue;
            }
        }
        out[x] = (uint8_t)was;
    }
    k->was  = was;
    k->runs = runs;
    return true;
}

/* Bytes deflated into o, behind the stream's own first ones if there are none before them. */
static uint8_t *pack(rfb_packer_t *k, int stream, uint8_t *o, const uint8_t *in, size_t n)
{
    if (!k->begun[stream]) {
        k->begun[stream] = true;
        *o++ = 0x78;
        *o++ = 0x01;
    }
    return o + espix_flate(&k->flate, o, in, n);
}

/* ------------------------------------------------------------------ */
/* Tight                                                               */
/* ------------------------------------------------------------------ */

/* Its pixels are red, green and blue for a viewer in 24 bits, whatever their places in its own. */
static bool is_rgb(const rfb_pf_t *pf)
{
    return pf->bpp == 32 && pf->depth == 24 && pf->true_color && pf->rmax == 255 && pf->gmax == 255 && pf->bmax == 255;
}

static uint8_t *tight_colors(uint8_t *o, const espix_px_t *px, int n, const rfb_pf_t *pf)
{
    if (!is_rgb(pf)) {
        for (int i = 0; i < n; i++) {
            o += rfb_pix(px[i], o, pf);
        }
        return o;
    }
    for (int i = 0; i < n; i++, o += 3) {
        const uint32_t v = px[i], r = v >> 11, g = v >> 5 & 63, b = v & 31;
        o[0] = (uint8_t)(r << 3 | r >> 2);
        o[1] = (uint8_t)(g << 2 | g >> 4);
        o[2] = (uint8_t)(b << 3 | b >> 2);
    }
    return o;
}

size_t rfb_pack_tight(rfb_packer_t *k, uint8_t *out, espix_px_t *tile, const rfb_src_t *s, espix_rect_t r, const rfb_pf_t *pf)
{
    uint8_t       *o   = out;
    const uint8_t *in  = k->idx;
    size_t         n   = (size_t)r.w * r.h;
    bool           few = true;

    palette_begin(k);
    for (int y = 0; y < r.h && few; y++) {
        few = palette_add(k, k->idx + (size_t)y * r.w, rfb_take(tile, s, r.x, r.y + y, r.w, 1), r.w, 256);
    }
    if (few && k->ncolors == 1) {
        *o++ = 0x80;                            /* one colour */
        return (size_t)(tight_colors(o, k->color, 1, pf) - out);
    }
    if (few) {
        /* Two colours would have to go as bits: a third, never used, keeps them bytes. */
        if (k->ncolors == 2) {
            k->color[k->ncolors++] = 0;
        }
        *o++ = 0x40;                            /* stream 0, and a filter: */
        *o++ = 1;                               /* a palette */
        *o++ = (uint8_t)(k->ncolors - 1);
        o = tight_colors(o, k->color, k->ncolors, pf);
    } else {
        *o++ = 0x00;                            /* stream 0, the pixels as they are */
        uint8_t *to = k->raw;
        for (int y = 0; y < r.h; y++) {
            to = tight_colors(to, rfb_take(tile, s, r.x, r.y + y, r.w, 1), r.w, pf);
        }
        in = k->raw;
        n  = (size_t)(to - in);
    }
    if (n < 12) {
        memcpy(o, in, n);                   /* so few go undeflated */
        return (size_t)(o + n - out);
    }
    uint8_t *const len = o;                     /* seven bits a byte, low ones first: always three bytes here */
    const size_t   m   = (size_t)(pack(k, 0, o + 3, in, n) - (o + 3));

    len[0] = (uint8_t)(m | 0x80);
    len[1] = (uint8_t)(m >> 7 | 0x80);
    len[2] = (uint8_t)(m >> 14);
    return (size_t)(len + 3 + m - out);
}

/* ------------------------------------------------------------------ */
/* ZRLE                                                                */
/* ------------------------------------------------------------------ */

/*
 * A pixel of its own: three bytes when the colour fits in three of a 32-bit pixel's four, from *off on. Its
 * depth is not asked, as other servers do not either: macOS says 32 and reads three.
 */
static int zrle_bytes(const rfb_pf_t *pf, int *off)
{
    *off = 0;
    if (pf->bpp == 32 && pf->true_color) {
        const uint32_t mask = ((uint32_t)pf->rmax << pf->rshift) | ((uint32_t)pf->gmax << pf->gshift)
                              | ((uint32_t)pf->bmax << pf->bshift);
        if ((mask & 0xFF000000u) == 0) {
            *off = pf->big_endian ? 1 : 0;
            return 3;
        }
        if ((mask & 0xFFu) == 0) {
            *off = pf->big_endian ? 0 : 1;
            return 3;
        }
    }
    return pf->bpp / 8;
}

static uint8_t *zrle_pixel(uint8_t *o, espix_px_t v, const rfb_pf_t *pf, int bytes, int off)
{
    uint8_t b[4];

    (void)rfb_pix(v, b, pf);
    memcpy(o, b + off, (size_t)bytes);
    return o + bytes;
}

static uint8_t *zrle_run(uint8_t *o, int len)
{
    for (len -= 1; len >= 255; len -= 255) {
        *o++ = 255;
    }
    *o++ = (uint8_t)len;
    return o;
}

/*
 * One tile: a colour, or numbers in a palette, packed into bits or as runs, or runs of colours, or
 * pixels, whichever is smallest. Anti-aliased text is a background run and a few shades.
 */
static uint8_t *zrle_tile(rfb_packer_t *k, uint8_t *o, const espix_px_t *px, int tw, int th, const rfb_pf_t *pf)
{
    const int n = tw * th;
    int       off;
    const int bytes = zrle_bytes(pf, &off);

    palette_begin(k);
    const bool few = palette_add(k, k->idx, px, n, 127);
    if (!few) {
        k->runs = 1;
        for (int i = 1; i < n; i++) {
            k->runs += px[i] != px[i - 1];
        }
    }
    const int np = k->ncolors, runs = k->runs, bits = (np <= 2) ? 1 : (np <= 4) ? 2 : 4;

    if (few && np == 1) {
        *o++ = 1;
        return zrle_pixel(o, px[0], pf, bytes, off);
    }
    enum { PIXELS, BITS, NUMBERS, RUNS } as = PIXELS;
    size_t best = (size_t)n * bytes;
    const size_t in_bits = (size_t)np * bytes + (size_t)th * ((tw * bits + 7) / 8), in_numbers = (size_t)np * bytes + (size_t)runs * 2;

    if (few && np <= 16 && in_bits < best) {
        best = in_bits, as = BITS;
    }
    if (few && in_numbers < best) {
        best = in_numbers, as = NUMBERS;
    }
    if ((size_t)runs * (bytes + 2) < best) {
        as = RUNS;
    }

    *o++ = (uint8_t)((as == BITS) ? np : (as == NUMBERS) ? 128 + np : (as == RUNS) ? 128 : 0);
    if (as == PIXELS) {
        for (int i = 0; i < n; i++) {
            o = zrle_pixel(o, px[i], pf, bytes, off);
        }
        return o;
    }
    for (int i = 0; i < np && as != RUNS; i++) {
        o = zrle_pixel(o, k->color[i], pf, bytes, off);
    }
    if (as == BITS) {
        for (int y = 0; y < th; y++) {
            unsigned acc = 0;
            int      have = 0;
            for (int x = 0; x < tw; x++) {
                acc = acc << bits | k->idx[y * tw + x];
                have += bits;
                if (have == 8) {
                    *o++ = (uint8_t)acc;
                    acc = 0, have = 0;
                }
            }
            if (have > 0) {
                *o++ = (uint8_t)(acc << (8 - have));
            }
        }
        return o;
    }
    for (int i = 0; i < n;) {
        const int from = i;
        while (++i < n && px[i] == px[from]) {
            if ((i & 15) == 0) {
                i += MAX(run_fours(px + i, n - i, px[from]) - 1, 0);
            }
        }
        if (as == RUNS) {
            o = zrle_run(zrle_pixel(o, px[from], pf, bytes, off), i - from);
        } else if (i - from == 1) {
            *o++ = k->idx[from];
        } else {
            *o++ = k->idx[from] | 0x80;
            o = zrle_run(o, i - from);
        }
    }
    return o;
}

size_t rfb_pack_zrle(rfb_packer_t *k, uint8_t *out, espix_px_t *tile, const rfb_src_t *s, espix_rect_t r, const rfb_pf_t *pf)
{
    uint8_t *to = k->raw;

    for (int y = 0; y < r.h; y += RFB_TILE) {
        for (int x = 0; x < r.w; x += RFB_TILE) {
            const int tw = MIN(r.w - x, RFB_TILE), th = MIN(r.h - y, RFB_TILE);
            to = zrle_tile(k, to, rfb_take(tile, s, r.x + x, r.y + y, tw, th), tw, th, pf);
        }
    }
    const size_t m = (size_t)(pack(k, 1, out + 4, k->raw, (size_t)(to - k->raw)) - (out + 4));

    out[0] = (uint8_t)(m >> 24), out[1] = (uint8_t)(m >> 16), out[2] = (uint8_t)(m >> 8), out[3] = (uint8_t)m;
    return m + 4;
}
