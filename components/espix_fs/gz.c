#include "espix_gz.h"

#include <errno.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

#include "esp_rom_crc.h"
#include "miniz.h"

#include "espix_mem.h"

#define HEAD 10
#define TAIL 8                  /* the CRC-32 and the size, unpacked */
#define IN   2048

/* ------------------------------------------------------------------ */
/* Packing                                                             */
/* ------------------------------------------------------------------ */

struct espix_gzip {
    FILE            *f;
    size_t           in, out;
    uint32_t         crc;
    bool             ok;
    tdefl_compressor d;
};

static mz_bool gzip_put(const void *buf, int len, void *ctx)
{
    espix_gzip_t *const z = ctx;

    z->ok   = z->ok && fwrite(buf, 1, (size_t)len, z->f) == (size_t)len;
    z->out += (size_t)len;
    return z->ok;
}

espix_gzip_t *espix_gzip_new(FILE *f)
{
    static const uint8_t head[HEAD] = { 0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 0xFF };
    espix_gzip_t *const z = espix_calloc(1, sizeof(*z));

    if (z != NULL) {
        z->f  = f;
        z->ok = true;
        tdefl_init(&z->d, gzip_put, z, 16 | TDEFL_GREEDY_PARSING_FLAG);
        gzip_put(head, HEAD, z);
    }
    return z;
}

bool espix_gzip_write(espix_gzip_t *z, const void *data, size_t len)
{
    z->crc = esp_rom_crc32_le(z->crc, data, len);
    z->in += len;
    return tdefl_compress_buffer(&z->d, data, len, TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY && z->ok;
}

size_t espix_gzip_size(const espix_gzip_t *z)
{
    return z->out;
}

bool espix_gzip_end(espix_gzip_t *z)
{
    const bool     done = tdefl_compress_buffer(&z->d, NULL, 0, TDEFL_FINISH) == TDEFL_STATUS_DONE;
    const uint32_t tail[2] = { z->crc, z->in };

    gzip_put(tail, TAIL, z);
    const bool ok = done && z->ok;
    free(z);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Unpacking                                                           */
/* ------------------------------------------------------------------ */

struct espix_gunzip {
    FILE              *f;
    size_t             size;
    bool               packed, end, bad;
    uint8_t           *out;             /* the last 32 KB, a ring */
    size_t             at, have;        /* of it, what the reader has not had */
    size_t             in_at, in_len;
    size_t             left;           /* bytes of f still to read */
    uint32_t           crc, crc_want, done;
    tinfl_decompressor d;
    uint8_t            in[IN];
};

/* Fills in[]; false at the end of the file. */
static bool gunzip_fill(espix_gunzip_t *z)
{
    z->in_at  = 0;
    z->in_len = fread(z->in, 1, MIN(IN, z->left), z->f);
    z->left  -= z->in_len;
    return z->in_len > 0;
}

/* Past the header, whose only optional part here is the name `gzip` puts there. */
static bool gunzip_head(espix_gunzip_t *z)
{
    if (!gunzip_fill(z) || z->in_len < HEAD + TAIL || z->in[2] != 8 || (z->in[3] & ~8) != 0) {
        return false;
    }
    z->in_at = HEAD;
    if (z->in[3] & 8) {
        while (z->in_at < z->in_len && z->in[z->in_at++] != 0) {
        }
    }
    z->in_len -= z->in_at;
    return true;
}

espix_gunzip_t *espix_gunzip_new(FILE *f)
{
    struct stat st;

    return (fstat(fileno(f), &st) == 0) ? espix_gunzip_new_part(f, 0, (size_t)st.st_size) : NULL;
}

espix_gunzip_t *espix_gunzip_new_part(FILE *f, long at, size_t len)
{
    espix_gunzip_t *const z = espix_any_calloc(1, sizeof(*z));
    uint8_t     magic[2];
    uint32_t    tail[2];

    if (z == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    z->f      = f;
    z->size   = len;
    z->left   = len;
    z->packed = len >= HEAD + TAIL && fseek(f, at, SEEK_SET) == 0 && fread(magic, 1, 2, f) == 2 &&
                magic[0] == 0x1F && magic[1] == 0x8B;
    if (z->packed) {
        z->out = espix_any_malloc(TINFL_LZ_DICT_SIZE);
        if (z->out == NULL) {
            free(z);
            errno = ENOMEM;
            return NULL;
        }
        z->bad = fseek(f, at + (long)len - TAIL, SEEK_SET) != 0 || fread(tail, 1, TAIL, f) != TAIL;
        if (!z->bad) {
            z->crc_want = tail[0];
            z->size     = tail[1];
        }
        tinfl_init(&z->d);
    }
    /* Deflate packs 1032 to 1 at best, and the decompressor goes on for ever where its input is cut off. */
    z->bad = z->bad || z->size / 1032 > len || fseek(f, at, SEEK_SET) != 0 || (z->packed && !gunzip_head(z));
    return z;
}

/* The next piece into the ring. */
static void gunzip_more(espix_gunzip_t *z)
{
    const bool more = z->in_len > 0 || gunzip_fill(z);
    size_t     in   = z->in_len;

    z->at   = z->done % TINFL_LZ_DICT_SIZE;
    z->have = TINFL_LZ_DICT_SIZE - z->at;
    const tinfl_status s = tinfl_decompress(&z->d, z->in + z->in_at, &in, z->out, z->out + z->at, &z->have,
                                            more ? TINFL_FLAG_HAS_MORE_INPUT : 0);
    z->in_at  += in;
    z->in_len -= in;
    z->done   += z->have;
    z->crc     = esp_rom_crc32_le(z->crc, z->out + z->at, z->have);
    z->end     = s == TINFL_STATUS_DONE;
    z->bad     = s < TINFL_STATUS_DONE || z->done > z->size ||
                 (in == 0 && z->have == 0 && !z->end) || (z->end && (z->crc != z->crc_want || z->done != z->size));
}

ssize_t espix_gunzip_read(espix_gunzip_t *z, void *buf, size_t len)
{
    size_t got = 0;

    if (!z->packed) {
        got = fread(buf, 1, MIN(len, z->left), z->f);
        z->left -= got;
        return ferror(z->f) ? -1 : (ssize_t)got;
    }
    while (got < len && !z->bad && (z->have > 0 || !z->end)) {
        const size_t n = MIN(len - got, z->have);
        memcpy((uint8_t *)buf + got, z->out + z->at, n);
        z->at   += n;
        z->have -= n;
        got     += n;
        if (z->have == 0 && !z->end) {
            gunzip_more(z);
        }
    }
    return z->bad ? -1 : (ssize_t)got;
}

size_t espix_gunzip_size(const espix_gunzip_t *z)
{
    return z->size;
}

void espix_gunzip_free(espix_gunzip_t *z)
{
    if (z != NULL) {
        free(z->out);
        free(z);
    }
}
