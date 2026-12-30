/*
 * Memory for espix itself.
 *
 * WiFi, DMA and the drivers need internal RAM, so espix uses the rest, PSRAM. A board without
 * PSRAM has the one kind, and everything here gives that.
 *
 *   espix_malloc() and its kind    PSRAM, and NULL when that is full
 *   espix_any_malloc() and its     PSRAM, else internal RAM: for what must still work when apps
 *   kind                           have taken the PSRAM, such as a login or a program's start
 *
 * free() frees them all. A table, a cache or a spare buffer that would be large without PSRAM
 * has a size for each: ESPIX_SIZE(with PSRAM, without).
 */
#pragma once

#include <stddef.h>

#include "esp_heap_caps.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_RAM_INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#if CONFIG_SPIRAM
#define ESPIX_RAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define ESPIX_SIZE(psram, internal) (psram)
#else
#define ESPIX_RAM ESPIX_RAM_INTERNAL
#define ESPIX_SIZE(psram, internal) (internal)
#endif

static inline void *espix_malloc(size_t size)
{
    return heap_caps_malloc(size, ESPIX_RAM);
}

static inline void *espix_calloc(size_t n, size_t size)
{
    return heap_caps_calloc(n, size, ESPIX_RAM);
}

static inline void *espix_realloc(void *p, size_t size)
{
    return heap_caps_realloc(p, size, ESPIX_RAM);
}

static inline void *espix_any_malloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, ESPIX_RAM, ESPIX_RAM_INTERNAL);
}

static inline void *espix_any_calloc(size_t n, size_t size)
{
    return heap_caps_calloc_prefer(n, size, 2, ESPIX_RAM, ESPIX_RAM_INTERNAL);
}

static inline void *espix_any_realloc(void *p, size_t size)
{
    return heap_caps_realloc_prefer(p, size, 2, ESPIX_RAM, ESPIX_RAM_INTERNAL);
}

/* The size rounded up to the alignment, so that no cache line is shared with a neighbour. */
static inline void *espix_memalign(size_t align, size_t size)
{
    return heap_caps_aligned_alloc(align, (size + align - 1) & ~(align - 1), ESPIX_RAM);
}

static inline void *espix_any_memalign(size_t align, size_t size)
{
    void *const p = espix_memalign(align, size);
    return (p != NULL) ? p : heap_caps_aligned_alloc(align, (size + align - 1) & ~(align - 1), ESPIX_RAM_INTERNAL);
}

#ifdef __cplusplus
}
#endif
