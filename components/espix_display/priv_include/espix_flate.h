/*
 * Deflate, fast rather than small, for pixels: one look for a match, by three bytes, and the fixed Huffman
 * codes, so any zlib unpacks it (RFC 1951). Its tables are 5 KB and belong in internal RAM; the ROM's
 * compressor has 160 KB of them in PSRAM and takes several times as long.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define ESPIX_FLATE_HASH 11
#define ESPIX_FLATE_MAX  65535                  /* bytes at a time */

typedef struct {
    uint16_t lit[256];                          /* a byte's code, reversed: eight bits, and nine from 144 on */
    uint16_t len[259];                          /* a length's code and extra bits: thirteen of code, three of how many, less seven */
    uint16_t at[1 << ESPIX_FLATE_HASH];         /* where three bytes were last seen, from 1 */
} espix_flate_t;

void espix_flate_init(espix_flate_t *f);

/* The most that n bytes come to. */
#define ESPIX_FLATE_BOUND(n) ((n) + (n) / 8 + 16)

/*
 * n bytes, as a piece of a zlib stream that ends on a byte. The stream's own first two, 78 01, are the
 * caller's to send, once; it has no end, as those of VNC have none.
 */
size_t espix_flate(espix_flate_t *f, uint8_t *out, const uint8_t *in, size_t n);
