/*
 * LVGL on espix, for apps: the screen (espix_gfx) as LVGL's display, the pointer and
 * keys as its input, the tick and sleep from the clock. Compiled with the app's own
 * LVGL and lv_conf.h (cmake/espix-lvgl.cmake), as LVGL's drivers for Linux's
 * framebuffer or NuttX are.
 *
 *     lv_init();
 *     lv_display_t *d = lv_espix_display_create(0, 0);
 *     lv_espix_pointer_create(d);
 *     lv_espix_keypad_create(d);
 *     ui_init();
 *     lv_espix_run(&stop);
 *     lv_deinit();
 */
#pragma once

#include <signal.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A window whose content is w x h under a desktop, else the screen at that size (0, 0: the
 * desktop's choice, or the screen as it is); NULL when there is no screen ('vnc start' or
 * 'display start' first). The display takes whatever size it got. Deleting the display, or
 * lv_deinit(), closes the window or gives the screen back.
 */
lv_display_t *lv_espix_display_create(int32_t w, int32_t h);

/* The pointer: a viewer's absolute one, a local mouse's moves, and the wheel. */
lv_indev_t *lv_espix_pointer_create(lv_display_t *d);

/* The keys, to the default group, which is created when there is none. */
lv_indev_t *lv_espix_keypad_create(lv_display_t *d);

/* LVGL's loop: input as it arrives and timers when due, until *stop is set or the window's
 * close button is pressed. */
void lv_espix_run(const volatile sig_atomic_t *stop);

#ifdef __cplusplus
}
#endif
