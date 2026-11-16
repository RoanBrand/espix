/*
 * LVGL on espix: a surface becomes an LVGL display that draws straight into the surface's
 * pixels, and input is fed to it as it arrives rather than polled.
 *
 * One LVGL instance for the kernel, and one task calls into it: whoever owns the
 * displays (the desktop's task). Nothing here locks; a caller on another task posts.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

#include "espix_display.h"

#ifdef __cplusplus
extern "C" {
#endif

/* lv_init() and the tick, once; later calls do nothing. */
void espix_lvgl_init(void);

/* Everything LVGL holds given back, its drawing threads among it; after the last display goes. */
void espix_lvgl_deinit(void);

/* Run LVGL's timers and refreshes; returns the milliseconds until it wants to run again. */
uint32_t espix_lvgl_run(void);

/* What a display drew, in its surface's coordinates, after it drew it. */
typedef void (*espix_lv_damage_fn)(void *ctx, espix_rect_t r);

/*
 * A display whose one buffer is `s` (LVGL's direct mode): only invalidated areas are drawn,
 * nothing is copied, and each drawn area is reported to `fn`. The surface must outlive it,
 * or be replaced with espix_lv_display_set_surface() first.
 */
lv_display_t *espix_lv_display_new(espix_surface_t *s, espix_lv_damage_fn fn, void *ctx);

/* A new surface, of any size, for the display: what a resize is. Redraws all of it. */
void espix_lv_display_set_surface(lv_display_t *d, espix_surface_t *s);

/* The display and its pointer and keypad, if any. */
void espix_lv_display_delete(lv_display_t *d);

/* The display's pointer, created on first use and fed with events rather than polled. */
lv_indev_t *espix_lv_pointer(lv_display_t *d);

/*
 * The pointer at (x, y) in the display's coordinates, pressed or not. A press on a vertical
 * scrollbar's track drags the scrollbar, as a mouse expects, instead of the content.
 */
void espix_lv_pointer_feed(lv_display_t *d, int x, int y, bool down);

/* True while a scrollbar has the pointer: the press is not the content's. */
bool espix_lv_pointer_grabbed(lv_display_t *d);

/*
 * The wheel: scroll whatever scrolls under (x, y) by `notches` (positive is down). An object
 * that scrolls itself (no LVGL scrolling) gets espix_lv_event_wheel() with an int* of notches.
 */
void     espix_lv_wheel(lv_display_t *d, int x, int y, int notches);
uint32_t espix_lv_event_wheel(void);

/* The display's keypad, with a group for focus; created on first use. */
lv_group_t *espix_lv_group(lv_display_t *d);

/* A key, as LV_KEY_* or a character, to the focused object of the display's group. */
void espix_lv_key_feed(lv_display_t *d, uint32_t key, bool down);

/* An X11 keysym as LVGL's key, or 0 for one LVGL has no use for. */
uint32_t espix_lv_keysym(uint32_t keysym);

/* Whether large opaque fills go to the PPA, where there is one; on unless a benchmark says. */
void espix_lv_accel_set(bool on);
bool espix_lv_accel(void);

/*
 * Render every display through one internal buffer of `bytes` (partial mode, copied into the
 * surface on flush) instead of straight into its surface; 0 goes back. False: no memory.
 */
bool espix_lv_partial_set(size_t bytes);

#ifdef __cplusplus
}
#endif
