/*
 * LVGL's settings for /lib/liblvgl.so.9 (tools/build-lvgl-so.sh). An app built against the
 * shared library compiles with these too, since they fix the layouts it is built with: a
 * change here that moves a structure is an ABI break. Anything not set is LVGL's default
 * (src/lv_conf_internal.h), which has every widget.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565

/* Drawing to RGB565 from the formats images come in; not 1-bit, L8, AL88, swapped or premultiplied. */
#define LV_DRAW_SW_SUPPORT_RGB565_SWAPPED         0
#define LV_DRAW_SW_SUPPORT_ARGB8888_PREMULTIPLIED 0
#define LV_DRAW_SW_SUPPORT_L8                     0
#define LV_DRAW_SW_SUPPORT_AL88                   0
#define LV_DRAW_SW_SUPPORT_I1                     0

/* Without an MMU a library's data is every process's: LVGL's state is one lv_global_t per process instead (lv_global_espix.c). */
#if ESPIX_NOMMU_APP
#define LV_ENABLE_GLOBAL_CUSTOM 1
#endif

/* libc.so's allocator, strings and printf. */
#define LV_USE_STDLIB_MALLOC  LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING  LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

/* Two drawing threads, as the desktop's LVGL has. */
#define LV_USE_OS                LV_OS_PTHREAD
#define LV_DRAW_SW_DRAW_UNIT_CNT 2

/* A frame every 16 ms: a timer fires on the first of the kernel's 4 ms ticks after its time, and is set a little into one. */
#define LV_DEF_REFR_PERIOD 14

#define LV_USE_LOG    1
#define LV_LOG_LEVEL  LV_LOG_LEVEL_WARN

/*
 * Without an MMU stdio and the OS calls are the app's own libc's, which a library cannot reach:
 * LVGL logs through the app (lv_espix.c), and reads no POSIX files.
 */
#if ESPIX_NOMMU_APP
#define LV_LOG_PRINTF   0
#define LV_USE_FS_POSIX 0
#else
#define LV_LOG_PRINTF   1
#define LV_USE_FS_POSIX 1
#endif

/* Measured on every display, shown on none unless the app asks (lv_espix.c hides it). */
#define LV_USE_SYSMON        1
#define LV_USE_PERF_MONITOR  1
#define LV_ESPIX_PERF_HIDDEN 1

#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_18 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_26 1

/* Images from files and memory, and the features apps reach for. */
#define LV_FS_POSIX_LETTER  'A'
#define LV_FS_POSIX_PATH    ""
#define LV_USE_LODEPNG      1
#define LV_USE_TJPGD        1
#define LV_USE_BMP          1
#define LV_USE_SNAPSHOT     1
#define LV_USE_QRCODE       1

/* Only an app's own build compiles the demos; the library has none. */
#define LV_USE_DEMO_WIDGETS   1
#define LV_USE_DEMO_BENCHMARK 1

#endif /* LV_CONF_H */
