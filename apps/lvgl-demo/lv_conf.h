/* LVGL's settings for this app; anything not set here is LVGL's default (src/lv_conf_internal.h). */
#ifndef LV_CONF_H
#define LV_CONF_H

/* The screen is RGB565. */
#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565

/* The app's own libc: its allocator, strings and printf. */
#define LV_USE_STDLIB_MALLOC  LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING  LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

/* Two drawing threads, as the desktop's LVGL has. */
#define LV_USE_OS                LV_OS_PTHREAD
#define LV_DRAW_SW_DRAW_UNIT_CNT 2

/* A frame every 16 ms: a timer fires on the first of the kernel's 4 ms ticks after its time, and is set a little into one. */
#define LV_DEF_REFR_PERIOD 14

#define LV_USE_LOG      1
#define LV_LOG_LEVEL    LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF   1

/* What the benchmark measures with. */
#define LV_USE_SYSMON       1
#define LV_USE_PERF_MONITOR 1

/* The sizes the widgets demo and the benchmark ask for. */
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_18 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_26 1

#define LV_USE_DEMO_WIDGETS   1
#define LV_USE_DEMO_BENCHMARK 1

#endif /* LV_CONF_H */
