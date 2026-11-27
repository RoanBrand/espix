/*
 * Windows for espix_gfx apps: the kernel-side contract between espix_gfx and the window
 * manager (the desktop). Not app ABI -- apps see espix_gfx.h.
 *
 * Wayland's model: the app draws its window's content into a buffer of its own and
 * commits what changed; the window manager composites from that buffer and routes
 * input to it. Neither side waits on the other's work: a commit only wakes the WM, which
 * takes the damage on its own task, and a WM that finds the app drawing leaves that part
 * for the app's next commit.
 */
#pragma once

#include <stdbool.h>

#include "espix_display.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The longest title an app gives, with its NUL: the desktop's. */
#define ESPIX_GFX_TITLE_MAX 48

/* One app window, as espix_gfx holds it; opaque to the window manager. */
typedef struct espix_gfx_win espix_gfx_win_t;

typedef struct {
    /* A window for `c` with content about *w x *h (0: the WM's choice), which it sets to what
     * it gave; ESPIX_GFX_FIXED in flags keeps that size. The WM's handle, or NULL where there
     * is no window to give. Never on the WM's task. */
    void *(*open)(espix_gfx_win_t *c, const char *title, int *w, int *h, unsigned flags);
    /* `c` committed: take it with espix_gfx_win_damage(). Any task; never blocks. */
    void (*wake)(void);
    /* The app is done with the window. Returns once the WM no longer reads its pixels. */
    void (*close)(void *win);
    /* The content's limits (espix_gfx_size_hints()). Never on the WM's task. */
    void (*hints)(void *win, int min_w, int min_h, int max_w, int max_h);
} espix_gfx_wm_t;

/* The WM starting (ops) or stopping (NULL). A stopping WM first lets go of every window. */
void espix_gfx_wm_set(const espix_gfx_wm_t *wm);

/* On the WM's task, for a window it holds: */

/* Content pixels committed since the last call (content coordinates), into *r; false for none. */
bool espix_gfx_win_damage(espix_gfx_win_t *c, espix_rect_t *r);
/* Draw the content inside `clip` (canvas) with its origin at (x, y), and `fill` where the
 * buffer does not reach. False while the app is drawing: that part is filled, and drawn again
 * at the app's next commit. */
bool espix_gfx_win_draw(espix_gfx_win_t *c, espix_canvas_t *cv, int x, int y, espix_rect_t clip,
                        espix_px_t fill);
/* What the app committed is on the canvas as of canvas seq `seq` (espix_canvas_seq()): the app
 * gets ESPIX_INPUT_FRAME once the display has taken that far. Not called for a hidden window. */
void espix_gfx_win_composited(espix_gfx_win_t *c, uint32_t seq);
/* The content is now w x h: a buffer that size, the old pixels in its corner, and the app told.
 * False when there is no room for it: the app keeps the size it has. */
bool espix_gfx_win_resize(espix_gfx_win_t *c, int w, int h);
/* Input for the app: POINTER in content coordinates, KEY while the window has the focus. */
void espix_gfx_win_input(espix_gfx_win_t *c, const espix_input_event_t *ev);
/* The close button: ESPIX_INPUT_CLOSE to the app, and SIGTERM on a second press. */
void espix_gfx_win_close_request(espix_gfx_win_t *c);
/* The WM let go of the window (it is stopping): the app is told to close, and draws for nobody. */
void espix_gfx_win_lost(espix_gfx_win_t *c);

#ifdef __cplusplus
}
#endif
