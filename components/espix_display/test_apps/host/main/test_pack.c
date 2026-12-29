/* What rfb_pack.c makes, unpacked by zlib and compared pixel by pixel, for random pictures of every sort. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <zlib.h>

#include "rfb_pack.h"

#define W RFB_PIECE_W
#define H RFB_PIECE_H

static espix_px_t s_px[W * H];
static uint8_t    s_out[RFB_PACK_ROOM], s_flat[W * H * 4 + 4096], s_got[W * H * 4];

void espix_cursor_draw(const espix_cursor_t *k, espix_px_t *px, int stride, int x0, int y0, int w, int h)
{
    (void)k, (void)px, (void)stride, (void)x0, (void)y0, (void)w, (void)h;
}

static size_t unpack(z_stream *z, const uint8_t *in, size_t n)
{
    z->next_in = (Bytef *)in, z->avail_in = (uInt)n, z->next_out = s_flat, z->avail_out = sizeof(s_flat);
    const int r = inflate(z, Z_SYNC_FLUSH);
    return (r == Z_OK && z->avail_in == 0) ? sizeof(s_flat) - z->avail_out : 0;
}

/* Colours from few to all, in runs from one pixel to many. */
static void picture(int colors, int run)
{
    espix_px_t c = 0;

    for (int i = 0; i < W * H; i++) {
        if (rand() % run == 0) {
            c = (espix_px_t)((unsigned)(rand() % colors) * 40503u);
        }
        s_px[i] = (i > W && rand() % 4 == 0) ? s_px[i - W] : c;
    }
}

/* Both leave the pixels in s_got, `size` bytes each, as they lay in the stream. */
static bool tight(z_stream *z, size_t n, int w, int h, int size)
{
    const uint8_t *p = s_out, *pal = NULL;
    int            colors = 0;
    size_t         want = (size_t)w * h * size;

    if (*p == 0x80) {
        for (int i = 0; i < w * h; i++) {
            memcpy(s_got + i * size, p + 1, size);
        }
        return n == 1u + size;
    }
    if (*p++ == 0x40) {
        if (*p++ != 1) {
            return false;
        }
        colors = *p++ + 1, pal = p, p += colors * size, want = (size_t)w * h;
    }
    const uint8_t *flat = p;
    if (want >= 12) {
        const size_t len = (p[0] & 127) | (size_t)(p[1] & 127) << 7 | (size_t)p[2] << 14;
        if (p + 3 + len != s_out + n || unpack(z, p + 3, len) != want) {
            return false;
        }
        flat = s_flat;
    }
    for (int i = 0; i < w * h; i++) {
        memcpy(s_got + i * size, pal ? pal + flat[i] * size : flat + i * size, size);
    }
    return colors != 2;
}

static int zrle_len(const uint8_t **p)
{
    int n = 1;
    while (**p == 255) {
        n += 255, (*p)++;
    }
    return n + *(*p)++;
}

static bool zrle(z_stream *z, size_t n, int w, int h, int size)
{
    const size_t   len = (size_t)s_out[0] << 24 | s_out[1] << 16 | s_out[2] << 8 | s_out[3], got = unpack(z, s_out + 4, len);
    const uint8_t *p = s_flat;

    if (len + 4 != n || got == 0) {
        return false;
    }
    for (int ty = 0; ty < h; ty += 64) {
        for (int tx = 0; tx < w; tx += 64) {
            const int      tw = MIN(w - tx, 64), th = MIN(h - ty, 64), as = *p++;
            const int      np = (as > 128) ? as - 128 : (as <= 16) ? as : 0, bits = (np <= 2) ? 1 : (np <= 4) ? 2 : 4;
            const uint8_t *pal = p;
            uint8_t        px[64 * 64 * 4];

            p += np * size;
            for (int i = 0; i < tw * th;) {
                if (as == 0 || as == 1) {
                    memcpy(px + i++ * size, as ? pal : p, size), p += as ? 0 : size;
                } else if (as <= 16) {
                    for (int y = 0; y < th; y++) {
                        for (int x = 0; x < tw; x++, i++) {
                            memcpy(px + i * size, pal + (p[x * bits / 8] >> (8 - bits - x * bits % 8) & ((1 << bits) - 1)) * size, size);
                        }
                        p += (tw * bits + 7) / 8;
                    }
                } else {
                    const uint8_t *c = p;
                    int            run = 1;
                    if (as == 128) {
                        p += size, run = zrle_len(&p);
                    } else {
                        c = pal + (*p & 127) * size;
                        if (*p++ & 128) {
                            run = zrle_len(&p);
                        }
                    }
                    while (run-- > 0) {
                        memcpy(px + i++ * size, c, size);
                    }
                }
            }
            for (int i = 0; i < tw * th; i++) {
                memcpy(s_got + ((ty + i / tw) * w + tx + i % tw) * size, px + i * size, size);
            }
        }
    }
    return p == s_flat + got;
}

int test_pack(void)
{
    static const int    colors[] = { 1, 2, 3, 4, 16, 17, 127, 128, 200, 256, 257, 5000, 65536 }, runs[] = { 1, 3, 40, 700 };
    static const rfb_pf_t formats[] = {
        { .bpp = 32, .depth = 24, .true_color = 1, .rmax = 255, .gmax = 255, .bmax = 255, .rshift = 16, .gshift = 8 },
        { .bpp = 32, .depth = 32, .true_color = 1, .rmax = 255, .gmax = 255, .bmax = 255, .rshift = 16, .gshift = 8 },     /* macOS */
        { .bpp = 32, .depth = 32, .true_color = 1, .rmax = 1023, .gmax = 1023, .bmax = 1023, .rshift = 20, .gshift = 10 },
        { .bpp = 16, .depth = 16, .true_color = 1, .rmax = 31, .gmax = 63, .bmax = 31, .rshift = 11, .gshift = 5 },
        { .bpp = 8, .depth = 8, .true_color = 1, .rmax = 7, .gmax = 7, .bmax = 3, .gshift = 3, .bshift = 6 },
    };
    static espix_px_t   tile[RFB_TILE * RFB_TILE];
    rfb_packer_t *const k = rfb_packer_new();
    z_stream            z[2] = { 0 };
    int                 bad = 0, done = 0;
    size_t              most = 0;

    inflateInit(&z[0]), inflateInit(&z[1]);
    for (size_t c = 0; c < sizeof(colors) / sizeof(colors[0]); c++) {
        for (size_t u = 0; u < sizeof(runs) / sizeof(runs[0]); u++) {
            picture(colors[c], runs[u]);
            for (int t = 0; t < 20; t++, done++) {
                const rfb_pf_t *const pf = &formats[t / 4];
                const int             size = (t < 4 || t == 5 || t == 7) ? 3 : pf->bpp / 8;
                const espix_rect_t r = { .w = (t % 4 < 2) ? W : 1 + rand() % W, .h = (t % 4 < 2) ? H : 1 + rand() % H };
                const rfb_src_t    src = { s_px, W, NULL };
                const size_t       n = (t & 1 ? rfb_pack_zrle : rfb_pack_tight)(k, s_out, tile, &src, r, pf);
                bool               ok = n <= RFB_PACK_ROOM && (t & 1 ? zrle : tight)(&z[t & 1], n, r.w, r.h, size);

                most = MAX(most, n);
                for (int i = 0; ok && i < r.w * r.h; i++) {
                    uint8_t b[4], *const got = s_got + i * size;
                    (void)rfb_pix(s_px[i / r.w * W + i % r.w], b, pf);
                    /* In 24 bits Tight has red first, whatever the viewer's own order. */
                    ok = (t < 4 && !(t & 1)) ? got[0] == b[2] && got[1] == b[1] && got[2] == b[0] : memcmp(got, b, size) == 0;
                }
                if (!ok) {
                    printf("pack: %s in %d bits, %d colours in runs of %d, %dx%d: WRONG\n", t & 1 ? "zrle" : "tight", pf->depth, colors[c], runs[u], r.w, r.h);
                    bad++;
                }
            }
        }
    }
    inflateEnd(&z[0]), inflateEnd(&z[1]);
    rfb_packer_free(k);
    printf("pack: %d pieces, the largest %zu bytes: %s\n", done, most, bad ? "failed" : "ok");
    return bad;
}
