/*
 * espix display service.
 *
 * A framebuffer in PSRAM, one input queue, and a backend that serves the
 * framebuffer over RFB (the protocol every VNC client speaks). The reason the
 * backend exists at all is that a desktop is developable before there is a
 * panel: any VNC client is the monitor. That matters here because the
 * accelerators worth having -- PPA for fill/blit/scale/convert, the JPEG codec
 * for encode, 2D-DMA for moves -- are all testable against a virtual screen,
 * and were otherwise blocked on hardware we do not have.
 *
 * The canvas is RGB565 because that is the format the hardware path wants:
 * PPA converts and scales it, the JPEG encoder eats it, and an RGB panel
 * matches it. A client that asks for something else is converted on the way
 * out (rfb.c) -- which is precisely the CPU fallback PPA will replace.
 *
 * Nothing here is allocated at boot. "vnc start" brings the desktop up and
 * "vnc stop" takes it down, the way Bluetooth and audio are already lazy: a
 * board that never opens a remote screen never pays for one.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The default desktop. 800x600 RGB565 is 960 KiB -- two of them, with the
 * staging copy the server sends from, still leave PSRAM nearly empty. */
#define ESPIX_DISPLAY_W         800
#define ESPIX_DISPLAY_H         600
#define ESPIX_DISPLAY_NAME_MAX  64

/* Most damage rectangles one update can carry. The list coalesces as it fills,
 * so this is a ceiling on work per frame rather than a limit on correctness. */
#define ESPIX_DISPLAY_DAMAGE_MAX 32

/* RGB565. */
typedef uint16_t espix_px_t;

/*
 * What a surface's pixels are. RGB565 is the display's own: the canvas, the
 * window buffers and the RFB encoder are 565 end to end. XRGB8888 is for an
 * app that renders 888 -- the PPA converts it to 565 on present, in hardware,
 * so the app does not pay a per-pixel conversion in its own blit.
 */
typedef enum {
    ESPIX_FMT_RGB565   = 0,
    ESPIX_FMT_XRGB8888 = 1,
} espix_fmt_t;

/* Bytes a pixel takes in that format. */
size_t espix_fmt_bpp(espix_fmt_t fmt);

typedef struct {
    int x, y, w, h;
} espix_rect_t;

/* Pending moves a backend will be told about; see espix_canvas_moved(). */
#define ESPIX_DISPLAY_MOVE_MAX 8

/*
 * Pixels that are where they are because they were somewhere else, and where
 * that was.
 *
 * This is what a dragged window is almost entirely made of, and it is worth
 * saying out loud because it is worth more than any amount of drawing faster: a
 * client that already has those pixels can be told to move them, which is
 * sixteen bytes on the wire rather than the hundred kilobytes the same
 * rectangle costs as pixels. RFC 6143 calls it CopyRect.
 */
typedef struct {
    espix_rect_t r;             /* where the pixels are now */
    int          sx, sy;        /* where they were */
} espix_move_t;

typedef struct espix_canvas espix_canvas_t;

/* ------------------------------------------------------------------ */
/* Canvas                                                              */
/* ------------------------------------------------------------------ */

/*
 * An RGB565 surface and the damage list the backend drains. Allocated in
 * PSRAM; NULL if there is not room.
 */
espix_canvas_t *espix_canvas_new(int w, int h, const char *name);
void            espix_canvas_free(espix_canvas_t *c);

/*
 * Replace the canvas's pixel buffer at a new size, in place.
 *
 * The object keeps its identity, so a caller that fetched it before the resize
 * is not left holding freed memory; only the buffer changes. Everything the
 * canvas held is discarded and the whole of it is marked damaged, because a
 * resize is a full repaint from the owner's model.
 */
esp_err_t       espix_canvas_resize(espix_canvas_t *c, int w, int h);

int         espix_canvas_width(const espix_canvas_t *c);
int         espix_canvas_height(const espix_canvas_t *c);
const char *espix_canvas_name(const espix_canvas_t *c);

/*
 * Locking. The desktop task draws, the RFB connection task reads, and every
 * mutation and every read of the pixels happens under this. The server copies
 * out of the canvas under the lock and encodes outside it, so a slow client
 * cannot freeze the cursor.
 */
void        espix_canvas_lock(espix_canvas_t *c);
void        espix_canvas_unlock(espix_canvas_t *c);
void       *espix_canvas_holder(const espix_canvas_t *c);  /* diagnostic */
/* The holder died still holding it; the lock stops protecting the canvas
 * rather than be force-released onto a freed task handle. See display.c. */
void        espix_canvas_orphan(espix_canvas_t *c);
espix_px_t *espix_canvas_pixels(espix_canvas_t *c);   /* w*h, RGB565 */

/* Drawing. All clip to the canvas and mark what they touched. */
void espix_canvas_fill(espix_canvas_t *c, espix_rect_t r, espix_px_t px);
void espix_canvas_blit(espix_canvas_t *c, int dst_x, int dst_y,
                       const espix_px_t *src, int src_w, int src_h, int src_stride);
void espix_canvas_outline(espix_canvas_t *c, espix_rect_t r, espix_px_t px);
/* The console's 8x16 font (Terminus): a glyph's sixteen rows, leftmost pixel the top bit; NULL: none. */
const uint8_t *espix_font16(uint32_t cp, bool bold);

/* n 8x16 cells from x, y, glyphs[i] in fg[i] on bg[i] (a NULL glyph is background); damaged as one. */
void espix_canvas_cells16(espix_canvas_t *c, int x, int y, int n, const uint8_t *const *glyphs,
                          const espix_px_t *fg, const espix_px_t *bg);

void espix_canvas_text(espix_canvas_t *c, int x, int y, const char *s,
                       espix_px_t fg, espix_px_t bg);

/* Damage: the rectangles changed since the last drain. */
/*
 * Move the pixels that are in `r` from (sx, sy), and note that they moved: a scroll. The
 * canvas slides them rather than repainting them, and a *client* that already has those
 * pixels can be told to move them too, which is CopyRect.
 *
 * The destination is not marked as damaged: the copy is the update for those pixels. Damage
 * not yet sent goes with it -- what was under the source is carried to the destination -- so
 * a caller repairs only what the move did *not* cover: the rows it uncovered.
 *
 * The source and the destination must both be inside the canvas.
 */
void   espix_canvas_move(espix_canvas_t *c, espix_rect_t r, int sx, int sy);

/*
 * The note without the move, for a caller that has already painted the pixels: a dragged
 * rectangle. Its next motion before an update continues the same note, so a fast drag is
 * still one copy from where the client last saw it.
 */
void   espix_canvas_moved(espix_canvas_t *c, espix_rect_t r, int sx, int sy);
size_t espix_canvas_move_take(espix_canvas_t *c, espix_move_t *out, size_t max);
void   espix_canvas_move_clear(espix_canvas_t *c);

void   espix_canvas_damage(espix_canvas_t *c, espix_rect_t r);

/* Called under the canvas lock on new damage or a move note; must not block. */
typedef void (*espix_display_damage_hook_t)(void);

/* Where the owner knows a moving picture is (canvas coordinates, or empty); under the canvas lock. */
/* The picture's own JPEG, exactly the photo rectangle: copies it to `out` and returns its
 * length, or 0 when it cannot stand in for the canvas right now. Under the canvas lock. */
typedef size_t (*espix_canvas_photo_jpeg_fn)(void *ctx, uint8_t *out, size_t cap);
/* With out NULL, the provider returns the size it would copy (0: none to give). */

void         espix_canvas_set_photo(espix_canvas_t *c, espix_rect_t r,
                                    espix_canvas_photo_jpeg_fn fn, void *ctx);
espix_rect_t espix_canvas_photo(const espix_canvas_t *c);
size_t       espix_canvas_photo_jpeg(const espix_canvas_t *c, uint8_t *out, size_t cap);

/*
 * The pointer, which the canvas holds as a sprite and a place, never as pixels: a backend draws
 * it into what it sends, or has the viewer draw it (RFB's Cursor pseudo-encoding). Its owner
 * sets the shape -- w x h, the hotspot at hx,hy, mask 1 where px is drawn -- and moves it; the
 * box it leaves and the one it takes are damage, unless the viewer draws it. gen counts every
 * new shape and every show or hide. All under the canvas lock.
 */
#define ESPIX_CURSOR_W 16
#define ESPIX_CURSOR_H 24
typedef struct {
    bool       shown;
    int        x, y;                /* the hotspot on the canvas */
    int        w, h, hx, hy;
    uint32_t   gen;
    espix_px_t px[ESPIX_CURSOR_W * ESPIX_CURSOR_H];
    uint8_t    mask[ESPIX_CURSOR_W * ESPIX_CURSOR_H];
} espix_cursor_t;
void                  espix_canvas_cursor_shape(espix_canvas_t *c, int w, int h, int hx, int hy,
                                                const espix_px_t *px, const uint8_t *mask);
void                  espix_canvas_cursor_at(espix_canvas_t *c, int x, int y, bool shown);
const espix_cursor_t *espix_canvas_cursor_get(const espix_canvas_t *c);
/* Its box on the canvas, empty when hidden. */
espix_rect_t          espix_canvas_cursor(const espix_canvas_t *c);
/* The viewer draws it: a move is not damage. */
void                  espix_canvas_cursor_remote(espix_canvas_t *c, bool on);
bool                  espix_canvas_cursor_is_remote(const espix_canvas_t *c);
/* The backend took (or will take) pixels beyond the damage -- a whole frame, or a moved rectangle
 * put back as damage -- for an owner that left part of the canvas stale while a viewer had it by
 * copies, and the count of those. Both under the lock. */
void                  espix_canvas_mark_full(espix_canvas_t *c);
uint32_t              espix_canvas_full_reads(const espix_canvas_t *c);
/* Pixels the owner has left undrawn while a viewer has them by copies (empty: none). Damage never
 * folds into them, and a damage list that collapses over them counts as a full read. Under the lock. */
void                  espix_canvas_set_hole(espix_canvas_t *c, espix_rect_t r);
/* The sprite drawn over px (stride in pixels), which holds w x h of the canvas from x0,y0. */
void                  espix_cursor_draw(const espix_cursor_t *k, espix_px_t *px, int stride,
                                        int x0, int y0, int w, int h);

void   espix_display_set_damage_hook(espix_display_damage_hook_t fn);
size_t espix_canvas_damage_take(espix_canvas_t *c, espix_rect_t *out, size_t max);
void   espix_canvas_damage_clear(espix_canvas_t *c);

/*
 * Frames, for pacing: every change to the canvas counts one, and the backend marks what it has
 * taken (under the lock) and says so (after it). A drawer that waits for its change to be taken
 * draws no faster than a viewer asks, which is a frame callback.
 */
typedef void (*espix_display_taken_hook_t)(void);
/*
 * The backend reading the pixels of `r` (what it took), between these, with the lock let go:
 * drawing goes on, and its damage goes next time. A move meanwhile is still a copy, but where its
 * source meets `r` the client may get torn pixels, so that part is damage at the destination; and
 * a resize keeps the pixels being read until the end. Both under the lock.
 */
void     espix_canvas_read_begin(espix_canvas_t *c, const espix_rect_t *r, size_t n);
void     espix_canvas_read_end(espix_canvas_t *c);
uint32_t espix_canvas_seq(const espix_canvas_t *c);
void     espix_canvas_mark_taken(espix_canvas_t *c);
void     espix_display_set_taken_hook(espix_display_taken_hook_t fn);
void     espix_display_taken(void);
/* Has the backend taken the canvas up to seq? True with no viewer: nobody is waiting for it. */
bool     espix_display_frame_taken(uint32_t seq);
bool   espix_canvas_damaged(const espix_canvas_t *c);

/* ------------------------------------------------------------------ */
/* Benchmark                                                           */
/* ------------------------------------------------------------------ */

/*
 * What one operation at one size costs, on each path that exists.
 *
 * `us_sw` is the software path -- the only one on the S3, which has no PPA, no
 * 2D-DMA and no JPEG codec at all, and therefore the one every target keeps.
 * `us_hw` is the accelerated path and is zero when there is none, with `hw`
 * naming it. Both are measured on the same board in the same run, because a
 * number from another chip is not a comparison.
 */
typedef struct {
    const char *op;         /* "fill" or "blit" */
    int         w, h;
    uint32_t    iters;
    uint64_t    px_per_iter;/* pixels touched per iteration, for the rate */
    uint32_t    us_sw;      /* the whole run, microseconds */
    uint32_t    us_hw;      /* ...and accelerated; 0 when there is none */
    const char *hw;         /* "PPA FILL", "2D-DMA", ... or NULL */
    bool        hw_ok;      /* the accelerated path produced the right pixels */
} espix_display_bench_t;

#define ESPIX_DISPLAY_BENCH_MAX 24

/* Fills up to `max` rows and returns how many. Allocates its own buffers. */
size_t espix_display_bench(espix_display_bench_t *out, size_t max);

/* A late PPA transaction the accelerator is waiting for, or how many there were this boot; NULL: none. */
const char *espix_display_accel_fault(void);

/* Below this many pixels the CPU beats the accelerator (measured: see docs/DISPLAY.md). */
#define ESPIX_DISPLAY_ACCEL_MIN_PX 2048

/*
 * A fill of the caller's own w x h picture (stride w, cache-line aligned, buf_size bytes as a
 * surface has), by the accelerator when it pays and is free. False: it was not done, so draw
 * it in software. For a renderer's own draw unit; everything else fills a surface.
 */
bool espix_display_accel_fill(espix_px_t *px, int w, int h, espix_rect_t r, espix_px_t v);

/* PPA blits checked pixel by pixel: the recorded hang's geometry, then `iters` random; failures or -1. */
int espix_display_ppa_stress(int iters, bool tight, char *out, size_t len);

/* PPA and the JPEG codec for `secs` seconds, on two tasks or (`serial`) one. */
int espix_display_dma_stress(int secs, bool serial, char *out, size_t len);

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

/*
 * A window's own pixels.
 *
 * The canvas is what a backend sends; a surface is what a window draws into
 * before the compositor puts it on the canvas. That distinction is the whole
 * reason for it: moving a window becomes a blit rather than a redraw, occlusion
 * and z-order fall out of the order the compositor blits in, and there is
 * something for an accelerator to accelerate -- a single canvas has nothing to
 * copy.
 *
 * Same primitives as the canvas and no damage list: what changed is the
 * compositor's business, and it knows, because it did the blitting.
 */
typedef struct espix_surface espix_surface_t;

/* PSRAM first, internal as a fallback, NULL when neither fits. */
espix_surface_t *espix_surface_new(int w, int h);
/* PSRAM only and zeroed, the pixels starting on an align boundary and filling whole multiples of it. */
espix_surface_t *espix_surface_new_aligned(int w, int h, size_t align);
/* The same with a format: RGB565 is the default, XRGB8888 an app's own 888 buffer. */
espix_surface_t *espix_surface_new_fmt(int w, int h, espix_fmt_t fmt);
espix_surface_t *espix_surface_new_aligned_fmt(int w, int h, espix_fmt_t fmt, size_t align);
/* Surfaces are counted: a reference more, and free drops one; the last frees the pixels. */
espix_surface_t *espix_surface_ref(espix_surface_t *s);
void             espix_surface_free(espix_surface_t *s);

int         espix_surface_width(const espix_surface_t *s);
int         espix_surface_height(const espix_surface_t *s);
espix_fmt_t espix_surface_format(const espix_surface_t *s);
/* The pixels as 565; an 888 surface's are espix_surface_bytes() and 4 bytes a pixel. */
espix_px_t *espix_surface_pixels(espix_surface_t *s);
uint8_t    *espix_surface_bytes(espix_surface_t *s);

/* The compositor and the window's own task both touch these pixels. */
void        espix_surface_lock(espix_surface_t *s);
void        espix_surface_unlock(espix_surface_t *s);

/* Drawing. All clip to the surface. None of them marks anything. */
void espix_surface_fill(espix_surface_t *s, espix_rect_t r, espix_px_t px);
/*
 * Scale the whole of `src` into `dst`, which must already be the size it should
 * end up. `dst` is RGB565 (the canvas or a window's buffer); `src` is 565 or
 * XRGB8888, which the PPA converts on the way.
 *
 * PPA SRM does it where there is hardware -- the hardware that already does the
 * 1:1 blit, at a size rather than at a copy -- and a nearest-neighbour loop does
 * it where there is not, which on the S3 is every time. The two are the same
 * function on purpose: a caller that fits an image to a window should not have to
 * know which board it is on, and the software path is the one that gets measured
 * against the hardware rather than the other way round.
 */
esp_err_t espix_surface_scale(espix_surface_t *dst, const espix_surface_t *src);

void espix_surface_blit(espix_surface_t *s, int dst_x, int dst_y,
                        const espix_px_t *src, int src_w, int src_h,
                        int src_stride);
void espix_surface_outline(espix_surface_t *s, espix_rect_t r, espix_px_t px);
void espix_surface_text(espix_surface_t *s, int x, int y, const char *str,
                        espix_px_t fg, espix_px_t bg);

/*
 * The compositor's one operation: a surface onto the canvas at (x, y), clipped
 * to the canvas, marking the damage. An accelerator's natural unit, and the
 * call that makes a window move cheap.
 */
void espix_canvas_blit_surface(espix_canvas_t *c, int x, int y,
                               const espix_surface_t *s);

/*
 * A rectangle of one, which is the compositor's operation most of the time.
 *
 * A window whose content changed by one cell should send one cell: redrawing
 * the whole surface and blitting all of it is the difference between a cursor
 * that keeps up and one that does not.
 */
void espix_canvas_blit_surface_rect(espix_canvas_t *c, int x, int y,
                                    const espix_surface_t *s, espix_rect_t r);

/*
 * Scale a surface to fill the canvas -- the whole-canvas case a game wants:
 * render small, and let PPA stretch it to whatever the screen is.
 */
void espix_canvas_scale_surface(espix_canvas_t *c, const espix_surface_t *s);

/* ------------------------------------------------------------------ */
/* Images                                                              */
/* ------------------------------------------------------------------ */

/*
 * Decode a JPEG held in memory into a new surface, or NULL.
 *
 * In memory, because the caller owns the file: reading it is not the display
 * service's job, and decoding is. The software path is TJpgDec in the ROM, which
 * the S3 and the S31 both carry -- so the fallback every target needs costs
 * nothing but the call, and the S3, which has no JPEG block at all, decodes in
 * software because that is all there is. The hardware path is the JPEG codec,
 * which the S31 and the P4 have.
 *
 * The caller frees the surface.
 */
espix_surface_t *espix_image_jpeg(const uint8_t *jpg, size_t len);

/*
 * Decode into a surface the caller already has, instead of a new one.
 *
 * The surface must be exactly the picture's size; a caller that decodes the
 * same shape repeatedly -- a video player, frame after frame -- is what this is
 * for. True when the surface now holds the picture.
 */
esp_err_t espix_image_jpeg_into(espix_surface_t *dst, const uint8_t *jpg,
                                size_t len);

/*
 * The JPEG encoder, in two calls because the driver owns its buffers.
 *
 * The other half of espix_image_jpeg_into(), and the primitive a Tight+JPEG
 * update is made of: the codec that decodes a photograph encodes one too, and
 * the encoder is what makes photographic rectangles affordable on the wire.
 *
 *   espix_px_t *in = espix_display_jpeg_input(w * h);   // NULL: no encoder
 *   ...fill in with the w x h rectangle...
 *   size_t n = espix_display_jpeg_encode(w, h, quality, out, cap);
 *
 * The input is the encoder's own allocation, handed back so the pixels go into
 * it once. Tightly packed, because the codec takes a picture and not a pitch:
 * a caller with a rectangle out of a wider buffer gathers it into here.
 * Returns the bytes written, or 0 when there is no encoder on this target.
 */
espix_px_t *espix_display_jpeg_input(size_t pixels);

/* Whether this target can encode JPEG at all; the S3 cannot. */
bool        espix_display_jpeg_can_encode(void);
/* The same, without the copy: *out is the encoder's buffer, valid until the next encode. */
size_t espix_display_jpeg_encode_in_place(int w, int h, int quality, const uint8_t **out);

size_t espix_display_jpeg_encode(int w, int h, int quality, void *out,
                                 size_t out_cap);

/*
 * Would this rectangle be better on the wire as a JPEG?
 *
 * The comparison the server makes for every rectangle it sends, exposed because
 * the thresholds in it are worth setting from measurements of real content
 * rather than from an opinion -- and a file, or the canvas itself, is a great
 * deal easier to point at than a running desktop. `colours` is how many
 * distinct RGB565 values a sampled grid held (capped at 256), `edges` how many
 * neighbouring pixels differed, and `jpeg` the verdict.
 */
typedef struct {
    uint32_t colours;
    uint32_t edges;
    uint32_t pairs;
    bool     jpeg;
} espix_display_class_t;

void espix_display_classify(const espix_px_t *px, int stride, int x, int y,
                            int w, int h, espix_display_class_t *out);

/*
 * Copy a rectangle of the canvas into a buffer: the rectangle at (dx, dy)
 * inside a picture dw x dh whose rows are dstride pixels apart, in an
 * allocation of at least dw * dh * 2 bytes rounded up to 128. Hardware (the
 * PPA) where it applies, software where it does not -- the copy is made either
 * way, and the return value only says which engine made it.
 */
bool espix_canvas_copy_rect(const espix_canvas_t *c, espix_rect_t r,
                            espix_px_t *dst, int dw, int dh, int dstride,
                            int dx, int dy);

/*
 * Both paths on one file, for the benchmark: software, and the codec where there
 * is one, with hw_ok saying whether the two agree -- so a fast wrong answer is
 * not worth more than a slow right one. Fills one row and returns false when the
 * file cannot be decoded at all. Which path espix_image_jpeg() picks is the
 * display service's business; this is the comparison, and it is the only reason
 * the hardware path is reachable other than through a picture on the screen.
 */
bool espix_image_bench(espix_display_bench_t *row, const uint8_t *jpg, size_t len);

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/*
 * One event queue, many sources: the RFB connection and USB HID, later touch.
 * The desktop consumes the queue and knows nothing about where an
 * event came from -- which is the whole reason a remote mouse works before a
 * local one exists.
 */
typedef enum {
    /* A viewer saying where the pointer *is*. Absolute, canvas coordinates. */
    ESPIX_INPUT_POINTER = 0,

    /*
     * A local device saying how far it *moved*. Relative, because that is what
     * a mouse reports -- and because the cursor's position has to live in
     * exactly one place. The desktop owns it, so a local mouse and a remote
     * one move the same cursor instead of each keeping its own idea of where it
     * is and fighting.
     */
    ESPIX_INPUT_MOTION,

    ESPIX_INPUT_KEY,

    /* An app window's close button (espix_gfx); no source posts it. */
    ESPIX_INPUT_CLOSE,

    /* An app window's content resized to x by y (espix_gfx); the next lock has it. */
    ESPIX_INPUT_RESIZE,

    /* What the app last presented has been taken: a good time to draw the next (espix_gfx). */
    ESPIX_INPUT_FRAME,

    /* An app window gained (x 1) or lost (x 0) the keyboard (espix_gfx). */
    ESPIX_INPUT_FOCUS,

    /* The pointer left an app window's content (espix_gfx). */
    ESPIX_INPUT_LEAVE,
} espix_input_kind_t;

typedef struct {
    espix_input_kind_t kind;

    /* POINTER: absolute. MOTION: a delta. Signed, because a mouse goes left. */
    int16_t            x, y;
    /*
     * POINTER: the RFB button mask, and the only event that carries one.
     *
     * MOTION does not, because a mouse's motion report is not where its buttons
     * live -- so an owner that cares about a drag holds this from the last
     * POINTER event and treats a change to or from zero as the press and the
     * release. Both sources deliver it that way: RFB in the event itself, and a
     * local mouse as a POINTER event when its button byte changes.
     */
    uint8_t            buttons;
    uint32_t           keysym;    /* KEY: an X11 keysym, as RFB delivers */
    bool               down;      /* KEY */
} espix_input_event_t;

/* Post an event from a source. Never blocks. */
void espix_display_input(const espix_input_event_t *ev);

/* The pointer's position, which the service owns because two sources feed it:
 * a viewer says where it is, a local mouse says how far it moved. Rendering it
 * is the owner's business -- a text console has no arrow. */
void espix_display_pointer(int *x, int *y);

/*
 * The character an X11 keysym stands for, or 0 for keys with no text meaning.
 * Here rather than in each source so that a viewer, a local keyboard and the
 * console cannot disagree about what a key produces.
 */
char espix_keysym_char(uint32_t keysym);

/* A task deleted mid-call (the process reaper): the 2D-DMA engine is given back if it held it. */
void espix_display_task_gone(void *task);

/* ------------------------------------------------------------------ */
/* The screen's owner                                                  */
/* ------------------------------------------------------------------ */

/*
 * The screen has exactly one owner. There is no window list, no focus and no
 * arbitration: ownership means "whose model is rendered to the canvas", so each
 * side keeps its own state and a switch is a repaint. That is what lets a
 * console keep running, invisibly, while a desktop is in front of it.
 *
 * Callbacks run in the context of whoever posted the input -- the RFB
 * connection task -- so they must be quick and must not block.
 */
typedef struct {
    const char *name;
    void (*input)(void *ctx, const espix_input_event_t *ev);
    void (*repaint)(void *ctx);   /* redraw the whole canvas from your model */
    /*
     * The canvas changed size. Re-clamp whatever absolute coordinates you hold
     * and repaint. Optional: a screen that lays itself out relative to the
     * canvas every time needs nothing here. Called with the canvas unlocked.
     */
    void (*resized)(void *ctx);
    /*
     * The canvas this screen wants to itself, or 0x0 for "leave it as it is".
     *
     * A full-screen app's mode -- not the user's desktop resolution. Applied
     * while this screen owns the canvas and put back when it releases, and
     * never written to /etc/display.conf: it is what lets a game have the
     * pipeline at its own size while the desktop keeps the size that was
     * chosen for it. A claim, not a request: a size the display will not take
     * is refused and logged, and the canvas stays as it was.
     */
    int full_w, full_h;
    /*
     * Drawn, not photographed: a viewer gets these pixels exactly, never as a lossy JPEG
     * guessed from their colours. Where the owner names a picture (espix_canvas_set_photo),
     * that picture may still go as its own JPEG.
     */
    bool lossless;
    void *ctx;
} espix_screen_t;

esp_err_t   espix_display_claim(const espix_screen_t *screen);
void        espix_display_release(const espix_screen_t *screen);
const char *espix_display_owner(void);   /* "" when the default content is up */
/* Whether the screen's owner asked for its pixels exactly; see espix_screen_t. */
bool        espix_display_lossless(void);

/*
 * Is this screen the one being rendered?
 *
 * Claiming gives a screen the canvas; it does not take it away from anyone
 * else, because a screen that has been taken over keeps its own model and
 * simply stops being drawn. So a screen that draws checks this first -- the
 * console does, and without it output from a console that is no longer on the
 * screen is painted over whatever replaced it.
 */
bool        espix_display_owns(const espix_screen_t *screen);

/*
 * What a viewer gets when nothing else owns the screen -- the on-screen
 * console. Registered by main, which is the only place that knows both the
 * display and the shell, and started only while a viewer is attached, so a
 * headless board pays for none of it.
 */
typedef struct {
    esp_err_t (*start)(void);   /* claim the screen and begin drawing */
    void      (*stop)(void);    /* release it and stop */
} espix_display_default_t;

/*
 * Whatever a viewer gets when nothing owns the screen -- the console, today.
 * The service does not draw it: it asks, and if the answer is no it clears the
 * canvas and says so.
 */
void espix_display_set_default(const espix_display_default_t *def);

/*
 * Suppress the default content (the console) while an app is starting, so the
 * screen a viewer sees between the desktop going away and the app's first
 * frame is blank rather than a console that has to be built and then thrown
 * away. Holding the screen through a launch is what the hold is for; it is not
 * a general "keep the console down".
 */
void espix_display_hold(bool on);

/*
 * Put back a size an app borrowed (espix_gfx_open_mode()) that its release
 * could not, for want of memory: the process layer calls it once an app's
 * memory is returned.
 */
void espix_display_settle(void);

void espix_display_viewer_attached(void);
void espix_display_viewer_detached(void);

/* ------------------------------------------------------------------ */
/* Service                                                             */
/* ------------------------------------------------------------------ */

/* The desktop canvas, or NULL when the display is down. */
espix_canvas_t *espix_display_canvas(void);
bool            espix_display_ready(void);

/*
 * Resize the screen, live. Reallocates the canvas, marks it damaged, and tells
 * the current owner so it can re-lay out. A viewer keeps its connection: the
 * RFB backend reports the new size with the ExtendedDesktopSize pseudo-encoding
 * and reallocates its staging copy. Fails with ESP_ERR_NO_MEM if the new buffer
 * does not fit, leaving the current size in place.
 */
esp_err_t       espix_display_resize(int w, int h);

/* Whether a size is one this service will take. Shared so the command, the
 * settings panel and the config file cannot disagree about the range. */
bool            espix_display_size_ok(int w, int h);

/*
 * Bring the desktop up, and take it down.
 *
 * Independent of any backend, because the canvas is what every output shares: a
 * panel needs it with no network at all, local input needs somewhere to land,
 * and a VNC session comes and goes underneath. So this is the only thing that
 * frees the canvas; stopping a backend is not.
 */
esp_err_t espix_display_start(void);
void      espix_display_stop(void);

/*
 * Bring the desktop up and listen for RFB clients on port. Idempotent:
 * starting an already-running server with the same port is a no-op, with a
 * different one it is an error.
 */
esp_err_t espix_display_vnc_start(uint16_t port);
void      espix_display_vnc_stop(void);

bool        espix_display_vnc_running(void);
uint16_t    espix_display_vnc_port(void);
int         espix_display_vnc_clients(void);
const char *espix_display_vnc_peer(void);   /* "192.168.1.5:52344", or "" */
/* What the last client offered, which decides whether a drag can be copies. */
const char *espix_display_vnc_encodings(void);

/*
 * The password VNC authentication falls back to when none has been set.
 *
 * Public on purpose. It exists so that a client which insists on a password --
 * macOS Screen Sharing, which will not connect without one -- works with no
 * setup at all, not to keep anyone out. Change it with `vnc password`, or turn
 * authentication off entirely with `vnc nopassword`.
 */
#define ESPIX_DISPLAY_VNC_DEFAULT_PASSWORD "espix"

/*
 * VNC authentication (RFB security type 2).
 *
 * The scheme is a single DES challenge and is weak by any modern measure: it
 * proves the client knows the password and protects nothing afterwards. It is
 * here for compatibility, because macOS Screen Sharing insists on a password
 * and against security type None waits for a challenge that never comes until
 * it gives up. Only the first eight characters are used, which is a property of
 * VNC rather than of this implementation.
 *
 * When a key exists the 3.3 handshake dictates authentication and the 3.7+
 * handshake offers both, None first -- so a viewer happy without a password
 * keeps working without one. That means the password is a compatibility
 * mechanism rather than a security boundary until the list is narrowed to
 * authentication alone.
 */
void espix_display_vnc_set_password(const char *pw);   /* NULL turns it off */
bool espix_display_vnc_auth_required(void);
bool espix_display_vnc_auth_is_default(void);

#ifdef __cplusplus
}
#endif
