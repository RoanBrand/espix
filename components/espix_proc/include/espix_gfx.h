/*
 * Graphics and input, for loadable apps.
 *
 * This is the surface a program draws on when it wants the whole screen, or a
 * window under a desktop, rather than a terminal: claim it, get a linear RGB565
 * framebuffer, draw, present, poll input, release. It is deliberately not a
 * widget toolkit -- a game, a video player and a paint program all want
 * "pixels, and the keys", and none of them wants espix's widgets.
 *
 * The shape is the one every software renderer already expects: a width, a
 * height, a row stride in pixels, and a pointer. That is what makes an engine
 * portable onto espix without an adapter, and it is why the types here are
 * plain C rather than espix's canvas object.
 *
 * What a screen is: the display service has exactly one owner at a time (the
 * console, the desktop, or this). espix_gfx_open() claims it, and
 * espix_gfx_close() releases it, at which point whatever owned it before -- or
 * the console -- comes back. A program that ends without closing -- killed,
 * crashed, hung up -- gives it back the same way when its process goes.
 *
 * The keyboard is the app's while it owns the screen, or its window has the
 * focus. A key its terminal would signal on -- ^C, ^\ and ^Z -- goes to that
 * terminal while ISIG is on there, as if typed into it, so it signals the
 * terminal's foreground group; an app that clears ISIG (tcsetattr), or one
 * started without a terminal, gets the key.
 *
 * RGB565 by default: the canvas is 565 end to end, the PPA scales it, and the
 * RFB encoder converts it to whatever the viewer asked for. A surface may be
 * XRGB8888 instead (espix_gfx_surface_new_fmt), which the PPA converts on
 * present; it is slower than 565, and for an app whose pixels are 888 already.
 * A surface that is not the screen's size is scaled to fill it on present,
 * which is how a renderer keeps a small internal resolution.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "espix_display.h"      /* espix_input_event_t, espix_rect_t */
#include "espix_draw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct espix_gfx espix_gfx_t;

/* A locked, drawable buffer. stride is in pixels, not bytes. */
typedef struct {
    int       w, h, stride;
    uint16_t *pixels;
} espix_gfx_fb_t;

/* ------------------------------------------------------------------ */
/* The screen                                                          */
/* ------------------------------------------------------------------ */

/*
 * Claim the screen. Returns NULL when there is no display up -- an app run
 * before 'vnc start' or 'display start' has nowhere to draw, and saying so is
 * better than drawing into nothing.
 *
 * espix_gfx_open_mode() is the same claim with a video mode: full_w and full_h
 * are the canvas the app wants to itself. A full-screen game names its own
 * size, and the desktop's resolution comes back when it closes. 0,0 -- what
 * espix_gfx_open() passes -- means "leave the canvas as it is", which is right
 * for an app that draws into a small surface and is happy for the display to
 * scale it up.
 *
 * The size is a claim, not a request: one the display will not take is refused
 * and logged, and the app draws at whatever it got.
 */
espix_gfx_t *espix_gfx_open(void);
espix_gfx_t *espix_gfx_open_mode(int full_w, int full_h);

/*
 * A window, where there is a desktop to put one in; the screen, at w x h, where there
 * is not -- the environment's call, so one binary runs both ways.
 *
 * In a window the app draws its content and the desktop draws the frame. w x h is the
 * size it opens at (0, 0: the desktop's choice); after that the size is the user's,
 * as on any desktop -- edges, corners, maximise -- and the app is sent
 * ESPIX_INPUT_RESIZE with the new size, which its next lock has. Read the size from
 * every lock. espix_gfx_lock() gives the content's buffer and present says what
 * changed in it; the desktop composites it and sends POINTER events in content
 * coordinates while the pointer is over it and ESPIX_INPUT_LEAVE when it goes, and
 * keys while it has the focus, with ESPIX_INPUT_FOCUS (x 1 or 0) as that changes.
 * The close button sends ESPIX_INPUT_CLOSE, and a second press SIGTERM.
 *
 * title NULL is the program's name. ESPIX_GFX_FIXED keeps the window at w x h, for a
 * UI laid out for one size. ESPIX_GFX_FULLSCREEN insists on the screen, as
 * espix_gfx_open_mode() does.
 */
#define ESPIX_GFX_FULLSCREEN 0x1u
#define ESPIX_GFX_FIXED      0x2u
espix_gfx_t *espix_gfx_open_window(const char *title, int w, int h, unsigned flags);

/* A window rather than the screen: the desktop draws the pointer over it, so the app does not. */
bool espix_gfx_is_window(const espix_gfx_t *g);

/*
 * The content sizes a window may take: at least min_w x min_h, at most max_w x max_h, 0 for no
 * limit there. Its edges stop at them and maximise goes no further; a window outside them is
 * resized into them. The screen ignores it.
 */
void espix_gfx_size_hints(espix_gfx_t *g, int min_w, int min_h, int max_w, int max_h);

/* Release the screen or the window; NULL is a no-op. A process may hold several windows. */
void         espix_gfx_close(espix_gfx_t *g);

/*
 * The screen's pixels, locked, at its native size. Pair every lock with
 * espix_gfx_present(), which marks what changed and unlocks -- or with
 * espix_gfx_unlock() to release it having drawn nothing.
 */
espix_gfx_fb_t espix_gfx_lock(espix_gfx_t *g);
void           espix_gfx_present(espix_gfx_t *g);
void           espix_gfx_present_rect(espix_gfx_t *g, int x, int y, int w, int h);
void           espix_gfx_unlock(espix_gfx_t *g);

/* ------------------------------------------------------------------ */
/* Off-screen surfaces                                                 */
/* ------------------------------------------------------------------ */

/*
 * A render target that is not the screen, so a program can draw at its own
 * resolution and let the hardware stretch it. PSRAM, RGB565.
 */
typedef struct espix_gfx_surface espix_gfx_surface_t;

espix_gfx_surface_t *espix_gfx_surface_new(int w, int h);
/* The same with a format: XRGB8888 for an app that renders 888; the PPA converts on present. */
espix_gfx_surface_t *espix_gfx_surface_new_fmt(int w, int h, espix_fmt_t fmt);
/* Its format; espix_gfx_fb_t has none, so apps built before formats keep its layout. */
espix_fmt_t          espix_gfx_surface_format(const espix_gfx_surface_t *s);
void                 espix_gfx_surface_free(espix_gfx_surface_t *s);
espix_gfx_fb_t       espix_gfx_surface_lock(espix_gfx_surface_t *s);
void                 espix_gfx_surface_unlock(espix_gfx_surface_t *s);

/*
 * It as a picture for espix_draw() (espix_draw.h), to draw on or from, good until it is freed. What
 * the lock is for holds there too: one thread at a time.
 */
espix_pic_t          espix_gfx_surface_pic(const espix_gfx_surface_t *s);

/*
 * Scale the whole surface to fill the screen, and mark it changed. PPA SRM
 * where there is one, a nearest-neighbour loop where there is not.
 */
void espix_gfx_present_surface(espix_gfx_t *g, const espix_gfx_surface_t *s);

/*
 * A rectangle of one, at the same coordinates: the damage-rectangle present a
 * renderer that draws into its own surface wants, and the one a window uses to
 * send what changed rather than all of it. (x, y, w, h) is in the surface's
 * coordinates and the window's or canvas's are the same.
 */
void espix_gfx_present_surface_rect(espix_gfx_t *g, const espix_gfx_surface_t *s,
                                    int x, int y, int w, int h);

/*
 * The window shows s from now on, as a Wayland compositor shows a client's
 * buffer: the desktop composites the app's own surface, with no copy and no
 * buffer of the window's, and keeps it while the app is idle or after it frees
 * s. (x, y, w, h) changed, w 0 for all of it. When this returns, the surface
 * attached before is the app's to draw again; a resize asks for one at the new
 * size. Not between espix_gfx_lock() and its present. The screen copies, as
 * espix_gfx_present_surface_rect() does.
 */
void espix_gfx_attach(espix_gfx_t *g, const espix_gfx_surface_t *s, int x, int y, int w, int h);

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/*
 * One pending event, or false when there is none. Never blocks: a game loop
 * polls this once a frame and gets on with drawing. An app that draws only when
 * something happens sleeps on espix_gfx_event_fd() instead.
 *
 * POINTER events carry absolute canvas coordinates and the button mask; MOTION
 * carries a delta; KEY carries an X11 keysym (see espix_keysym_char() for the
 * character a key stands for).
 *
 * FRAME says what was last presented has been taken -- by the viewer, as the
 * display sends it; with no viewer, at once; for a window, once the desktop has
 * composited it, and not while it is hidden. A good time to draw the next
 * frame: an app that waits for it draws at the viewer's pace. One is queued at
 * a time, so an app that ignores them loses no other events.
 */
bool espix_gfx_poll_event(espix_gfx_t *g, espix_input_event_t *ev);

/*
 * A descriptor that is readable while events wait, for poll() or select() beside
 * the app's sockets, pipes and timeouts, as a Wayland or X11 connection's is. Take
 * the events with espix_gfx_poll_event(), until it says there are none. The same
 * one every time; it closes with g, so the app neither reads nor closes it. -1
 * when the process has no descriptor to spare.
 */
int espix_gfx_event_fd(espix_gfx_t *g);

#ifdef __cplusplus
}
#endif
