/*
 * libvterm as espix's terminals use it: the desktop's window and the on-screen
 * console. What is the same for both lives here -- the library set up, its
 * colours resolved to RGB565, a cell made ready to draw, a key encoded, and box
 * drawing as shapes -- and each draws with its own hands.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vterm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The default colours: light grey on near black. */
#define ESPIX_VT_FG 0xDCDFE4
#define ESPIX_VT_BG 0x15171C

typedef struct {
    VTerm       *vt;
    VTermScreen *vs;
    uint16_t     pal[256];          /* every indexed colour as RGB565, resolved once */
    uint16_t     fg, bg;            /* the defaults, RGB565 */
    bool         ctrl, alt, shift;  /* an RFB key event carries no modifiers: they are keys */
} espix_vt_t;

/*
 * A terminal of rows x cols: PSRAM, UTF-8, xterm's sixteen as Tango, bold as
 * bright, damage merged across scrolls, `cbs` for the screen and `out` for what
 * it answers or encodes. False: out of memory.
 */
bool espix_vt_init(espix_vt_t *v, int rows, int cols, bool altscreen,
                   const VTermScreenCallbacks *cbs, void *user,
                   void (*out)(const char *s, size_t len, void *user));
void espix_vt_free(espix_vt_t *v);

#define ESPIX_VT_BOLD       0x01
#define ESPIX_VT_UNDERLINE  0x02
#define ESPIX_VT_DEFAULT_BG 0x04

/* A cell as drawn: colours resolved, reverse applied, concealed text blank. */
typedef struct {
    uint32_t ch;
    uint16_t fg, bg;
    uint8_t  attr;
    uint8_t  width;
} espix_vt_cell_t;

void     espix_vt_cell(const espix_vt_t *v, int row, int col, espix_vt_cell_t *out);
uint16_t espix_vt_rgb565(const espix_vt_t *v, VTermColor c);

/* Shift, Ctrl and Alt are keys of their own: true when `keysym` was one, now noted. */
bool espix_vt_modifier(espix_vt_t *v, uint32_t keysym, bool down);

/* A key press, encoded by libvterm in its current modes; the bytes arrive at `out`. */
void espix_vt_key(espix_vt_t *v, uint32_t keysym);

/* Box drawing and block elements are drawn as shapes: a font's leave seams between cells. */
bool espix_vt_shape(uint32_t cp);

/* Fill x1..x2, y1..y2 inclusive in `c` at `opa` (255 opaque; the shades of U+2591-2593 are less). */
typedef void (*espix_vt_fill_fn)(void *ctx, int x1, int y1, int x2, int y2, uint16_t c, uint8_t opa);

/* One shape cell at x, y of cw x ch pixels. */
void espix_vt_draw_shape(uint32_t cp, int x, int y, int cw, int ch, uint16_t c,
                         espix_vt_fill_fn fill, void *ctx);

#ifdef __cplusplus
}
#endif
