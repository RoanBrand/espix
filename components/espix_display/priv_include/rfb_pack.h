/*
 * Pieces of the screen packed for a viewer, as Tight or as ZRLE: numbers in a palette where the colours
 * allow it, deflated either way. From pixels to bytes and nothing else; rfb.c does the talking.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espix_display.h"
#include "espix_flate.h"

/* RFC 6143's pixel format, as the viewer asked for it. */
typedef struct {
    uint8_t  bpp, depth, big_endian, true_color;
    uint16_t rmax, gmax, bmax;
    uint8_t  rshift, gshift, bshift;
} rfb_pf_t;

typedef struct rfb_packer rfb_packer_t;

/* Where the pixels are: the canvas, and a pointer to draw over it for a viewer that does not (or NULL). */
typedef struct {
    const espix_px_t     *px;
    int                   stride;
    const espix_cursor_t *ov;
} rfb_src_t;

#define RFB_TILE    64                          /* a ZRLE tile's side */
#define RFB_PIECE_W (2 * RFB_TILE)              /* the largest rectangle to pack at once */
#define RFB_PIECE_H RFB_TILE
#define RFB_PACK_RAW  (RFB_PIECE_W * RFB_PIECE_H * 4 + 16)
#define RFB_PACK_ROOM (ESPIX_FLATE_BOUND(RFB_PACK_RAW) + 256 * 4 + 16)      /* what a piece may write */

/* One a connection, as each encoding is one zlib stream from the first piece to the last. NULL without memory. */
rfb_packer_t *rfb_packer_new(void);
void          rfb_packer_free(rfb_packer_t *k);

/* A rectangle no larger than a piece into out, and how many bytes that took. tile: room for RFB_TILE squared. */
size_t rfb_pack_tight(rfb_packer_t *k, uint8_t *out, espix_px_t *tile, const rfb_src_t *s, espix_rect_t r, const rfb_pf_t *pf);
size_t rfb_pack_zrle(rfb_packer_t *k, uint8_t *out, espix_px_t *tile, const rfb_src_t *s, espix_rect_t r, const rfb_pf_t *pf);

/* w x h pixels at x,y of the source, packed together: read once, as the canvas may change meanwhile. */
const espix_px_t *rfb_take(espix_px_t *tile, const rfb_src_t *s, int x, int y, int w, int h);

/* One pixel in the viewer's format, and how many bytes it took. */
static inline int rfb_pix(espix_px_t px, uint8_t *dst, const rfb_pf_t *pf)
{
    const int      bytes = pf->bpp / 8;
    const uint32_t r5 = (uint32_t)((px >> 11) & 0x1F);
    const uint32_t g6 = (uint32_t)((px >> 5) & 0x3F);
    const uint32_t b5 = (uint32_t)(px & 0x1F);

    uint32_t r, g, b;
    if (pf->rmax == 255 && pf->gmax == 255 && pf->bmax == 255) {
        r = (r5 << 3) | (r5 >> 2);
        g = (g6 << 2) | (g6 >> 4);
        b = (b5 << 3) | (b5 >> 2);
    } else {
        const uint32_t r8 = (r5 << 3) | (r5 >> 2);
        const uint32_t g8 = (g6 << 2) | (g6 >> 4);
        const uint32_t b8 = (b5 << 3) | (b5 >> 2);
        r = pf->rmax ? (r8 * pf->rmax + 127) / 255 : 0;
        g = pf->gmax ? (g8 * pf->gmax + 127) / 255 : 0;
        b = pf->bmax ? (b8 * pf->bmax + 127) / 255 : 0;
    }

    const uint32_t v = (r << pf->rshift) | (g << pf->gshift) | (b << pf->bshift);

    if (bytes == 1) {
        dst[0] = (uint8_t)v;
    } else if (bytes == 2) {
        if (pf->big_endian) {
            dst[0] = (uint8_t)(v >> 8); dst[1] = (uint8_t)v;
        } else {
            dst[0] = (uint8_t)v;        dst[1] = (uint8_t)(v >> 8);
        }
    } else if (pf->big_endian) {
        dst[0] = (uint8_t)(v >> 24); dst[1] = (uint8_t)(v >> 16);
        dst[2] = (uint8_t)(v >> 8);  dst[3] = (uint8_t)v;
    } else {
        dst[0] = (uint8_t)v;         dst[1] = (uint8_t)(v >> 8);
        dst[2] = (uint8_t)(v >> 16); dst[3] = (uint8_t)(v >> 24);
    }
    return bytes;
}
