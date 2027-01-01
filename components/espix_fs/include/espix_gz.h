/*
 * gzip files, by the compressor and the decompressor in the chip's ROM. The loader has this file too.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "sdkconfig.h"

/* Packing takes 170 KB of memory, which only PSRAM has; unpacking 45 KB. */
#if CONFIG_SPIRAM
#define ESPIX_GZIP 1
#else
#define ESPIX_GZIP 0
#endif

/* The room to have for n bytes of a kernel, which packs to two thirds. */
#define ESPIX_GZIP_ROOM(n) ((n) / 10 * 7)

typedef struct espix_gzip espix_gzip_t;
typedef struct espix_gunzip espix_gunzip_t;

/* Packs what is written into f, which stays the caller's; NULL without the memory. */
espix_gzip_t *espix_gzip_new(FILE *f);
bool espix_gzip_write(espix_gzip_t *z, const void *data, size_t len);
size_t espix_gzip_size(const espix_gzip_t *z);      /* bytes in f so far */
bool espix_gzip_end(espix_gzip_t *z);               /* and frees it; false when something was not written */

/* Reads f from its start, unpacked if it is a gzip file and as it is if not; NULL with errno set. */
espix_gunzip_t *espix_gunzip_new(FILE *f);
espix_gunzip_t *espix_gunzip_new_part(FILE *f, long at, size_t len);        /* len bytes of it from `at` */
ssize_t espix_gunzip_read(espix_gunzip_t *z, void *buf, size_t len);    /* short only at the end; -1 when it is damaged */
size_t espix_gunzip_size(const espix_gunzip_t *z);  /* unpacked */
void espix_gunzip_free(espix_gunzip_t *z);
