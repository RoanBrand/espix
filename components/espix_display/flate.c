#include "espix_flate.h"

#include <string.h>

static uint32_t reversed(uint32_t v, int bits)
{
    uint32_t r = 0;

    for (; bits > 0; bits--, v >>= 1) {
        r = r << 1 | (v & 1);
    }
    return r;
}

void espix_flate_init(espix_flate_t *f)
{
    static const uint16_t base[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };

    for (int i = 0; i < 256; i++) {
        f->lit[i] = (uint16_t)((i < 144) ? reversed(0x30 + i, 8) : reversed(0x190 + i - 144, 9));
    }
    for (int n = 3, k = 0; n <= 258; n++) {
        while (k < 28 && n >= base[k + 1]) {
            k++;
        }
        const int extra = (k < 8 || k == 28) ? 0 : (k - 4) / 4, sym = 257 + k;
        const int bits  = (sym < 280) ? 7 : 8;
        f->len[n] = (uint16_t)(reversed((sym < 280) ? sym - 256 : 0xC0 + sym - 280, bits) | (uint32_t)(n - base[k]) << bits);
        /* bits + extra is 7 to 13, the code at most 13 bits: kept as 13 bits of code and 3 of (bits + extra - 7). */
        f->len[n] = (uint16_t)(f->len[n] | (uint32_t)(bits + extra - 7) << 13);
    }
}

typedef struct {
    uint8_t *o;
    uint32_t acc;
    int      n;             /* bits in it: under 16 between calls */
} bits_t;

/* Up to 16 bits at a time. */
static inline __attribute__((always_inline)) void put(bits_t *b, uint32_t v, int n)
{
    b->acc |= v << b->n;
    b->n   += n;
    if (b->n >= 16) {
        b->o[0] = (uint8_t)b->acc;
        b->o[1] = (uint8_t)(b->acc >> 8);
        b->o   += 2;
        b->acc >>= 16;
        b->n    -= 16;
    }
}

/* A match: its length's code, then how far back it is. */
static inline __attribute__((always_inline)) void put_match(bits_t *b, const espix_flate_t *f, size_t len, uint32_t back)
{
    static const uint8_t five[32] = { 0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30, 1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23 };
    const uint32_t code = f->len[len], d = back - 1;

    put(b, code & 0x1FFF, 7 + (int)(code >> 13));
    if (d < 4) {
        put(b, five[d], 5);
    } else {
        const int top = 31 - __builtin_clz(d), extra = top - 1;
        put(b, five[top * 2 + (int)(d >> extra & 1)], 5);
        put(b, d & ((1u << extra) - 1), extra);
    }
}

size_t espix_flate(espix_flate_t *f, uint8_t *out, const uint8_t *in, size_t n)
{
    bits_t               b   = { .o = out };
    const uint8_t       *p   = in;
    const uint8_t *const end = in + n;

    memset(f->at, 0, sizeof(f->at));
    put(&b, 2, 3);                              /* a block with the fixed codes, and not the last */
    if (n >= 4) {
        uint32_t v = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
        while (p + 3 < end) {
            uint16_t *const      slot = &f->at[(v * 0x9E3779B1u) >> (32 - ESPIX_FLATE_HASH)];
            const uint32_t       seen = *slot;
            const uint8_t *const was  = in + seen - 1;

            *slot = (uint16_t)(p - in + 1);
            if (seen == 0 || was[0] != p[0] || was[1] != p[1] || was[2] != p[2] || p - was > 32768) {
                const uint32_t lit = *p;
                put(&b, f->lit[lit], 8 + (lit >= 144));
                p++;
                v = v >> 8 | (uint32_t)p[2] << 16;
                continue;
            }
            const uint8_t *const stop = (end - p > 258) ? p + 258 : end;
            const uint8_t *q = p + 3, *w = was + 3;
            while (q < stop && *q == *w) {
                q++, w++;
            }
            put_match(&b, f, (size_t)(q - p), (uint32_t)(p - was));
            p = q;
            if (p + 3 < end) {
                v = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
            }
        }
    }
    for (; p < end; p++) {
        put(&b, f->lit[*p], 8 + (*p >= 144));
    }
    put(&b, 0, 7);                              /* the end of the block, */
    put(&b, 0, 3);                              /* and an empty stored one, which ends on a byte */
    for (; b.n > 0; b.n -= 8, b.acc >>= 8) {
        *b.o++ = (uint8_t)b.acc;
    }
    memcpy(b.o, "\x00\x00\xFF\xFF", 4);
    return (size_t)(b.o + 4 - out);
}
