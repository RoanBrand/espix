/*
 * The desktop: a canvas, an input queue, and the little bit of drawing that
 * makes a remote screen obviously working -- a background, a cursor, and a
 * window that echoes keys.
 *
 * Every pixel here is drawn by the CPU, on purpose. This is the reference the
 * accelerators get measured against: PPA FILL replaces espix_canvas_fill, PPA
 * SRM/BLEND replaces the blit and the cursor composite, and the encoder in
 * rfb.c is where the JPEG codec goes. Keeping the CPU path correct and slow
 * is what makes "is the hardware actually faster" an answerable question.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "soc/soc_caps.h"

#if SOC_PPA_SUPPORTED
#include "driver/ppa.h"
#include "esp_private/esp_cache_private.h"
#include "esp_memory_utils.h"
#endif

#include "espix_display.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_dma2d.h"
#include "font_console.h"

#define TAG "display"

/*
 * The screen size, remembered across boots.
 *
 * One key=value per line like every other espix config: /etc/display.conf with
 * width= and height=. Absent or malformed means the built-in default, so a board
 * that has never been resized reads exactly as it did before this existed, and a
 * hand-written file works too.
 */
#define DISPLAY_CONF_PATH "/etc/display.conf"

bool espix_display_size_ok(int w, int h)
{
    return w >= 320 && w <= 1920 && h >= 200 && h <= 1200;
}

static bool display_conf_read(int *w, int *h)
{
    char b[16];

    if (!espix_fs_conf_get(DISPLAY_CONF_PATH, "width", b, sizeof(b))) {
        return false;
    }
    const int rw = atoi(b);
    if (!espix_fs_conf_get(DISPLAY_CONF_PATH, "height", b, sizeof(b))) {
        return false;
    }
    const int rh = atoi(b);

    if (!espix_display_size_ok(rw, rh)) {
        return false;
    }
    *w = rw;
    *h = rh;
    return true;
}

static void display_conf_write(int w, int h)
{
    FILE *f = fopen(DISPLAY_CONF_PATH, "w");
    if (f == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "cannot write %s", DISPLAY_CONF_PATH);
        return;
    }
    fprintf(f, "# espix display configuration\n");
    fprintf(f, "width=%d\n", w);
    fprintf(f, "height=%d\n", h);
    fclose(f);
}

/*
 * This target's accelerator blocks, for the benchmark to report against: the
 * S3 has none of them, the S31 and P4 have all three. `soc_caps.h` rather than
 * a Kconfig option, because the question is what the chip has and not what the
 * build was asked for.
 */
#define GFX_ACCEL ((SOC_PPA_SUPPORTED ? 1 : 0) + (SOC_DMA2D_SUPPORTED ? 1 : 0))

/* The font table in font8x8.c. Bit 0 of a row byte is the leftmost pixel. */
extern const unsigned char espix_font8x8[128][8];

#define RGB565(r, g, b) \
    ((espix_px_t)((((r) & 0xF8u) << 8) | (((g) & 0xFCu) << 3) | (((b) & 0xF8u) >> 3)))

/*
 * What the canvas is cleared to when nothing owns it. Deliberately not a
 * desktop colour: the service has no opinion about what a desktop looks like,
 * and this is only what a viewer sees in the gap between one owner releasing
 * and the next claiming -- which is normally the console, and is normally
 * never seen at all.
 */
#define COL_BG RGB565(0x10, 0x12, 0x16)

/* ------------------------------------------------------------------ */
/* Canvas                                                              */
/* ------------------------------------------------------------------ */

struct espix_canvas {
    int              w, h;
    char             name[ESPIX_DISPLAY_NAME_MAX];
    espix_px_t      *px;          /* w * h, RGB565, PSRAM */
    SemaphoreHandle_t lock;
    bool             lock_orphaned;   /* holder died holding it; see the lock */
    espix_rect_t     damage[ESPIX_DISPLAY_DAMAGE_MAX];
    int              ndamage;
    espix_move_t     moves[ESPIX_DISPLAY_MOVE_MAX];
    int              nmoves;
    bool             move_follow; /* the one note is a dragged rectangle a next motion continues */
    espix_rect_t     photo;       /* where the owner says a picture is, or empty */
    espix_canvas_photo_jpeg_fn photo_fn;
    void            *photo_ctx;
    espix_cursor_t   cursor;
    bool             cursor_remote;   /* the viewer draws it */
    uint32_t         full_reads;      /* whole canvases the backend has taken */
    espix_rect_t     hole;            /* pixels the owner has not drawn; damage does not grow into them */
    uint32_t         seq;         /* one more for every change */
    uint32_t         taken;       /* the seq the backend has taken everything up to */
    bool             reading;     /* the backend reads px without the lock */
    espix_rect_t     read[ESPIX_DISPLAY_DAMAGE_MAX];  /* ...and where */
    int              nread;
    espix_px_t      *read_px;     /* the pixels it reads */
    espix_px_t      *retired;     /* those pixels, resized away while it reads */
};

/*
 * A surface is the same pixels without the backend's bookkeeping: no name, no
 * damage list. The stride is carried separately even though it is the width
 * today, because every accelerator wants it as its own argument and pretending
 * otherwise is how a padded buffer becomes a rewrite later.
 */
struct espix_surface {
    int               w, h, stride;
    espix_fmt_t       fmt;
    espix_px_t       *px;
    SemaphoreHandle_t lock;
    uint32_t          refs;       /* its owner's, and a window's that shows it (espix_gfx_attach) */
};

size_t espix_fmt_bpp(espix_fmt_t fmt)
{
    return (fmt == ESPIX_FMT_XRGB8888) ? 4u : 2u;
}

static espix_rect_t rect_clip_wh(espix_rect_t r, int w, int h)
{
    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w > w ? w : r.x + r.w;
    int y1 = r.y + r.h > h ? h : r.y + r.h;
    return (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

static espix_rect_t rect_clip(const espix_canvas_t *c, espix_rect_t r)
{
    return rect_clip_wh(r, c->w, c->h);
}

static espix_rect_t rect_union(espix_rect_t a, espix_rect_t b)
{
    int x0 = a.x < b.x ? a.x : b.x;
    int y0 = a.y < b.y ? a.y : b.y;
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

/* Where both are; empty (w or h <= 0) when they do not meet. */
static espix_rect_t rect_meet(espix_rect_t a, espix_rect_t b)
{
    int x0 = a.x > b.x ? a.x : b.x;
    int y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    return (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

/* Touching counts as overlapping: two rectangles that share an edge are one
 * update, not two. */
static bool rect_touches(espix_rect_t a, espix_rect_t b)
{
    return !(b.x > a.x + a.w || b.x + b.w < a.x ||
             b.y > a.y + a.h || b.y + b.h < a.y);
}

/*
 * A pixel buffer: PSRAM first, internal as a fallback, and cache-line aligned.
 *
 * The alignment is not decoration. PPA and the 2D-DMA engine both require an
 * external-memory buffer to be aligned to the cache line, and an unaligned one
 * is a driver error rather than a slower path -- so it is cheaper to allocate
 * everything this way than to discover which operations need it.
 */
#define BUF_ALIGN 128

/*
 * The bytes a w x h RGB565 buffer needs, rounded up to whole cache lines.
 *
 * The *size* has to be aligned as well as the address, and that is not obvious:
 * PPA checks both (`out.buffer addr or out.buffer_size not aligned to cache line
 * size`) and refuses the transaction otherwise, so a buffer that is exactly as
 * large as its pixels is unaligned whenever w*h*2 is not a multiple of 128 --
 * which is most sizes. A 456x186 window is 169632 bytes, so every window blit
 * silently fell back to the software loop until this was rounded.
 */
static size_t buf_size(int w, int h)
{
    const size_t bytes = (size_t)w * (size_t)h * sizeof(espix_px_t);
    return (bytes + BUF_ALIGN - 1) & ~(size_t)(BUF_ALIGN - 1);
}

static void *buf_alloc(size_t bytes)
{
    /* Rounded here too, so a caller that passes a raw size still gets a buffer
     * large enough for the aligned size it will be described by. */
    bytes = (bytes + BUF_ALIGN - 1) & ~(size_t)(BUF_ALIGN - 1);

    void *p = heap_caps_aligned_alloc(BUF_ALIGN, bytes,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_aligned_alloc(BUF_ALIGN, bytes,
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

/* Defined with the PPA below: a buffer a lost transaction may still write. */
static bool ppa_quarantined(const void *p);

static void buf_free(void *p)
{
    if (!ppa_quarantined(p)) {
        heap_caps_free(p);
    }
}

espix_canvas_t *espix_canvas_new(int w, int h, const char *name)
{
    if (w <= 0 || h <= 0) {
        return NULL;
    }

    espix_canvas_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }

    c->px = buf_alloc((size_t)w * h * sizeof(espix_px_t));
    if (c->px == NULL) {
        free(c);
        return NULL;
    }

    c->lock = xSemaphoreCreateMutex();
    if (c->lock == NULL) {
        heap_caps_free(c->px);
        free(c);
        return NULL;
    }

    c->w = w;
    c->h = h;
    snprintf(c->name, sizeof(c->name), "%s", name != NULL ? name : "canvas");
    return c;
}

void espix_canvas_free(espix_canvas_t *c)
{
    if (c == NULL) {
        return;
    }
    if (c->lock != NULL) {
        vSemaphoreDelete(c->lock);
    }
    buf_free(c->px);
    free(c);
}

/*
 * Replace the pixel buffer, in place, at a new size.
 *
 * The object is not reallocated on purpose: the desktop and the RFB connection
 * both fetch the canvas per call rather than caching it, so keeping its identity
 * and swapping only the buffer is what makes a live resize safe to do from
 * another task. The swap is under the canvas lock, so a draw runs entirely
 * before it or entirely after -- and every draw reads its width, height and
 * pixels *after* taking that lock.
 *
 * The new buffer is allocated before the lock is taken, so a resize that cannot
 * fit leaves the current canvas exactly as it was.
 */
esp_err_t espix_canvas_resize(espix_canvas_t *c, int w, int h)
{
    if (c == NULL || w <= 0 || h <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (w == c->w && h == c->h) {
        return ESP_OK;
    }

    espix_px_t *px = buf_alloc(buf_size(w, h));
    if (px == NULL) {
        return ESP_ERR_NO_MEM;
    }

    espix_canvas_lock(c);

    espix_px_t *old = c->px;
    c->px      = px;
    c->w       = w;
    c->h       = h;
    c->ndamage = 0;
    c->nmoves  = 0;
    c->hole    = (espix_rect_t){ 0, 0, 0, 0 };
    c->photo   = (espix_rect_t){ 0, 0, 0, 0 };
    c->photo_fn = NULL;
    espix_canvas_damage(c, (espix_rect_t){ 0, 0, w, h });

    /* The backend's read goes on in the old pixels, freed when it ends. */
    if (c->reading && old == c->read_px) {
        c->retired = old;
        old        = NULL;
    }
    espix_canvas_unlock(c);

    buf_free(old);
    return ESP_OK;
}

int         espix_canvas_width(const espix_canvas_t *c)  { return c->w; }
int         espix_canvas_height(const espix_canvas_t *c) { return c->h; }
const char *espix_canvas_name(const espix_canvas_t *c)   { return c->name; }

/*
 * The lock is a plain mutex, and its one hazard is an app killed while it
 * holds it. A FreeRTOS mutex records its holder and walks that TCB on the next
 * give, so force-releasing it once the holder has been deleted reads freed
 * memory -- the same hazard the SSH transport meets with its transmit lock,
 * and it solves it the same way: orphan the lock rather than give it back.
 * The cost is that the canvas is no longer mutually exclusive for the rest of
 * the boot; the alternative is a watchdog reset instead of a torn frame.
 */
void espix_canvas_lock(espix_canvas_t *c)
{
    if (!c->lock_orphaned) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
    }
}

void espix_canvas_unlock(espix_canvas_t *c)
{
    if (!c->lock_orphaned) {
        xSemaphoreGive(c->lock);
    }
}

/*
 * Who holds the canvas, or NULL when nobody does.
 *
 * For a diagnostic: a task waiting on this lock says nothing about why, and
 * the answer is always another task. FreeRTOS records the holder for a mutex,
 * so the question is answerable rather than a guess.
 */
void *espix_canvas_holder(const espix_canvas_t *c)
{
    return (void *)xSemaphoreGetMutexHolder(c->lock);
}

/* Called by the process layer when a process died still holding the lock. */
void espix_canvas_orphan(espix_canvas_t *c)
{
    c->lock_orphaned = true;
}

espix_px_t *espix_canvas_pixels(espix_canvas_t *c) { return c->px; }

/* ------------------------------------------------------------------ */
/* Damage                                                              */
/* ------------------------------------------------------------------ */

/* A backend's wake-up: called under the canvas lock whenever there is news. */
static espix_display_damage_hook_t s_damage_hook;

void espix_display_set_damage_hook(espix_display_damage_hook_t fn)
{
    s_damage_hook = fn;
}

static void damage_notify(void)
{
    const espix_display_damage_hook_t fn = s_damage_hook;

    if (fn != NULL) {
        fn();
    }
}

static int64_t rect_area(espix_rect_t r) { return (int64_t)r.w * r.h; }

/* What a fold may add and still be one rectangle rather than two: a few tiles. */
#define DAMAGE_SLACK (32 * 32)

static bool rect_inside(espix_rect_t in, espix_rect_t out)
{
    return in.x >= out.x && in.y >= out.y && in.x + in.w <= out.x + out.w && in.y + in.h <= out.y + out.h;
}

/* A fold whose box takes in hole pixels neither half had: pixels the owner has not drawn. */
static bool grows_into_hole(const espix_canvas_t *c, espix_rect_t a, espix_rect_t b, espix_rect_t u)
{
    const espix_rect_t uh = rect_meet(u, c->hole);

    if (uh.w <= 0 || uh.h <= 0) {
        return false;
    }
    return !rect_inside(uh, a) && !rect_inside(uh, b);
}

/*
 * Fold into what it touches when the box around both adds little, and keep folding: growing can
 * bring it into contact with another. A fold that would add a lot stays two rectangles -- the
 * strips a dragged window uncovers are an L, and its box is the whole window -- even where they
 * overlap a little, which sends those pixels twice. Every fold shortens the list, so it ends.
 */
void espix_canvas_damage(espix_canvas_t *c, espix_rect_t r)
{
    r = rect_clip(c, r);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }
    c->seq++;
    damage_notify();

    for (int i = 0; i < c->ndamage; i++) {
        const espix_rect_t d = c->damage[i];
        const espix_rect_t u = rect_union(d, r);

        if (rect_touches(d, r) && rect_area(u) <= rect_area(d) + rect_area(r) + DAMAGE_SLACK &&
            !grows_into_hole(c, d, r, u)) {
            r            = u;
            c->damage[i] = c->damage[--c->ndamage];
            i            = -1;          /* grown: look again */
        }
    }

    if (c->ndamage < ESPIX_DISPLAY_DAMAGE_MAX) {
        c->damage[c->ndamage++] = r;
        return;
    }

    /* Full: one box around everything is the cheapest correct answer. */
    for (int i = 0; i < c->ndamage; i++) {
        r = rect_union(r, c->damage[i]);
    }
    c->damage[0] = r;
    c->ndamage   = 1;
    if (rect_meet(r, c->hole).w > 0 && rect_meet(r, c->hole).h > 0) {
        c->full_reads++;                /* the hole will be read: its owner has to send it again */
    }
}

void espix_canvas_set_hole(espix_canvas_t *c, espix_rect_t r) { c->hole = r; }

size_t espix_canvas_damage_take(espix_canvas_t *c, espix_rect_t *out, size_t max)
{
    size_t n = 0;
    while (c->ndamage > 0 && n < max) {
        out[n++] = c->damage[--c->ndamage];
    }
    return n;
}

void espix_canvas_damage_clear(espix_canvas_t *c) { c->ndamage = 0; }

uint32_t espix_canvas_seq(const espix_canvas_t *c) { return c->seq; }

void espix_canvas_mark_taken(espix_canvas_t *c) { c->taken = c->seq; }

void espix_canvas_read_begin(espix_canvas_t *c, const espix_rect_t *r, size_t n)
{
    if (n > ESPIX_DISPLAY_DAMAGE_MAX) {
        c->read[0] = (espix_rect_t){ 0, 0, c->w, c->h };     /* not expected: all of it */
        n          = 1;
    } else {
        memcpy(c->read, r, n * sizeof(c->read[0]));
    }
    c->nread   = (int)n;
    c->reading = true;
    c->read_px = c->px;
}

void espix_canvas_read_end(espix_canvas_t *c)
{
    espix_px_t *old = c->retired;

    c->nread   = 0;
    c->reading = false;
    c->read_px = NULL;
    c->retired = NULL;
    buf_free(old);
}

static espix_display_taken_hook_t s_taken_hook;

void espix_display_set_taken_hook(espix_display_taken_hook_t fn)
{
    s_taken_hook = fn;
}

void espix_display_taken(void)
{
    const espix_display_taken_hook_t fn = s_taken_hook;

    if (fn != NULL) {
        fn();
    }
}

/*
 * Take one move note, merging it into the note already pending when it is the
 * same rectangle still moving.
 *
 * This is the difference between a drag that is CopyRects and a drag that is
 * pixels. The client is told where to copy *from* once -- its framebuffer still
 * holds the rectangle at the stored source, because nothing has been sent since
 * that note was taken -- and the stored destination is carried along by each
 * later motion's delta. Without it, a drag faster than the frame rate leaves
 * several notes, the backend only turns exactly one into a CopyRect, and every
 * motion re-sends the window as pixels. Measured on the board: 69% of drag
 * updates went as pixels, 85 KB mean and 331 KB worst, with the wire 67% of the
 * update. See docs/PROFILING.md.
 *
 * `r` is the destination and `sx,sy` the source, both already inside the
 * canvas -- the two callers differ only in how they got them there.
 */
/* `a` without `b`, in up to four pieces; returns how many. */
static int rect_cut(espix_rect_t a, espix_rect_t b, espix_rect_t out[4])
{
    const int x0 = (a.x > b.x) ? a.x : b.x;
    const int y0 = (a.y > b.y) ? a.y : b.y;
    const int x1 = (a.x + a.w < b.x + b.w) ? a.x + a.w : b.x + b.w;
    const int y1 = (a.y + a.h < b.y + b.h) ? a.y + a.h : b.y + b.h;
    int       n  = 0;

    if (x1 <= x0 || y1 <= y0) {
        out[0] = a;
        return 1;
    }
    if (y0 > a.y)            { out[n++] = (espix_rect_t){ a.x, a.y, a.w, y0 - a.y }; }
    if (y1 < a.y + a.h)      { out[n++] = (espix_rect_t){ a.x, y1, a.w, a.y + a.h - y1 }; }
    if (x0 > a.x)            { out[n++] = (espix_rect_t){ a.x, y0, x0 - a.x, y1 - y0 }; }
    if (x1 < a.x + a.w)      { out[n++] = (espix_rect_t){ x1, y0, a.x + a.w - x1, y1 - y0 }; }
    return n;
}

/*
 * Damage not yet sent, as a move leaves it. What was waiting under the source travels with the
 * pixels, because a client's copy carries its own stale version along; what the destination
 * covered is the copy's now. Damage taken after the move is not touched and is sent as itself.
 */
static void damage_carry(espix_canvas_t *c, espix_rect_t r, int sx, int sy)
{
    espix_rect_t       old[ESPIX_DISPLAY_DAMAGE_MAX];
    const int          n   = c->ndamage;
    const espix_rect_t src = { sx, sy, r.w, r.h };

    memcpy(old, c->damage, (size_t)n * sizeof(old[0]));
    c->ndamage = 0;
    for (int i = 0; i < n; i++) {
        espix_rect_t parts[4];
        const int    np = rect_cut(old[i], r, parts);

        for (int k = 0; k < np; k++) {
            espix_canvas_damage(c, parts[k]);
        }
        const espix_rect_t m = rect_meet(old[i], src);
        if (m.w > 0 && m.h > 0) {
            espix_canvas_damage(c, (espix_rect_t){ m.x + r.x - sx, m.y + r.y - sy, m.w, m.h });
        }
    }
}

/*
 * A move while the backend reads: what it is sending from under the source may be torn, so a
 * client's copy would carry that along. Only that part goes as pixels, at the destination; the
 * rest of the source is what the client already holds.
 */
static void read_carry(espix_canvas_t *c, espix_rect_t r, int sx, int sy)
{
    const espix_rect_t src = { sx, sy, r.w, r.h };

    for (int i = 0; i < c->nread; i++) {
        const espix_rect_t m = rect_meet(c->read[i], src);
        if (m.w > 0 && m.h > 0) {
            espix_canvas_damage(c, (espix_rect_t){ m.x + r.x - sx, m.y + r.y - sy, m.w, m.h });
        }
    }
}

/* `follow`: a dragged rectangle, whose next motion continues this note rather than starting one. */
static void canvas_note_move(espix_canvas_t *c, espix_rect_t r, int sx, int sy, bool follow)
{
    c->seq++;
    damage_notify();

    /* A note continued here began during this read, if one is going: its carry is done. */
    if (c->nmoves == 1 && follow && c->move_follow) {
        espix_move_t *m = &c->moves[0];

        damage_carry(c, r, sx, sy);
        int           x0, y0, x1, y1;

        m->r.x += r.x - sx;
        m->r.y += r.y - sy;

        /*
         * Clipped into the canvas, with its source taken along by the same
         * amount -- rather than dropped, which is what a window at the edge of
         * the screen used to pay for. A dropped note is not a smaller copy, it
         * is *no* copy: the whole rectangle goes as pixels instead.
         */
        x0 = m->r.x < 0 ? 0 : m->r.x;
        y0 = m->r.y < 0 ? 0 : m->r.y;
        x1 = m->r.x + m->r.w;
        y1 = m->r.y + m->r.h;
        if (x1 > c->w) { x1 = c->w; }
        if (y1 > c->h) { y1 = c->h; }

        if (x1 <= x0 || y1 <= y0) {
            c->nmoves = 0;
            espix_canvas_damage(c, r);
            return;
        }

        m->sx += x0 - m->r.x;
        m->sy += y0 - m->r.y;
        m->r = (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };

        if (m->sx < 0 || m->sy < 0 || m->sx + m->r.w > c->w ||
            m->sy + m->r.h > c->h) {
            c->nmoves = 0;              /* the source has left: send pixels */
            espix_canvas_damage(c, r);
        }
        return;
    }

    /*
     * Anything else after a note -- a scroll after a scroll, a scroll after a drag -- cannot be
     * one copy of the client's framebuffer: the earlier note becomes pixels, and this move's
     * source takes them along like any other damage.
     */
    for (int i = 0; i < c->nmoves; i++) {
        espix_canvas_damage(c, c->moves[i].r);
    }
    damage_carry(c, r, sx, sy);
    if (c->reading) {
        read_carry(c, r, sx, sy);
    }
    c->moves[0]    = (espix_move_t){ .r = r, .sx = sx, .sy = sy };
    c->nmoves      = 1;
    c->move_follow = follow;
}

/* The note without the move: for a caller that has already painted the pixels
 * and only wants a client told that they moved. */
void espix_canvas_moved(espix_canvas_t *c, espix_rect_t r, int sx, int sy);

void espix_canvas_move(espix_canvas_t *c, espix_rect_t r, int sx, int sy)
{
    if (c == NULL || c->px == NULL) {
        return;
    }
    if (sx < 0 || sy < 0 || r.x < 0 || r.y < 0 ||
        sx + r.w > c->w || sy + r.h > c->h ||
        r.x + r.w > c->w || r.y + r.h > c->h) {
        return;                     /* a move from or to off-screen: not a move */
    }
    if (r.w <= 0 || r.h <= 0) {
        return;
    }

    /*
     * The pixels, first. Rows rather than one block, because the destination is
     * in the same buffer: which way to walk depends on which way it is going, or
     * a row would be written before another one has read it. Horizontal overlap
     * inside a row is memmove's problem, and it has one.
     */
    const int dx = sx - r.x;
    const int dy = sy - r.y;

    /* Source below: top row first, so each row is read before it is written over. */
    for (int i = 0; i < r.h; i++) {
        const int         k   = (dy > 0) ? i : (r.h - 1 - i);
        espix_px_t       *dst = c->px + (size_t)(r.y + k) * c->w + r.x;
        const espix_px_t *src = dst + (ptrdiff_t)dy * c->w + dx;

        memmove(dst, src, (size_t)r.w * sizeof(espix_px_t));
    }
    /* Its own note: a scroll's next move is a new one, not this one going on. */
    canvas_note_move(c, r, sx, sy, false);
}

void espix_canvas_moved(espix_canvas_t *c, espix_rect_t r, int sx, int sy)
{
    if (c == NULL) {
        return;
    }
    /*
     * Both rectangles have to be inside the canvas, and clipped by the same
     * amount. A destination clipped without its source is a copy *from* a
     * rectangle that does not exist -- and a window may be dragged half off the
     * screen, which is exactly when it happens. One real client refused the
     * update and closed the connection, with the source named: 513x247 at
     * 292,43, five pixels past the right edge.
     *
     * So the translation is kept and both ends are clipped together; if the
     * source cannot come along, the note is dropped and the pixels are sent as
     * pixels instead, which is always right.
     */
    const int dx = sx - r.x;
    const int dy = sy - r.y;

    r = rect_clip_wh(r, c->w, c->h);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }

    sx = r.x + dx;
    sy = r.y + dy;

    if (sx < 0 || sy < 0 || sx + r.w > c->w || sy + r.h > c->h) {
        return;                     /* not a copy of anything that exists */
    }
    canvas_note_move(c, r, sx, sy, true);
}

size_t espix_canvas_move_take(espix_canvas_t *c, espix_move_t *out, size_t max)
{
    size_t n = 0;
    while (c->nmoves > 0 && n < max) {
        out[n++] = c->moves[--c->nmoves];
    }
    return n;
}

void espix_canvas_move_clear(espix_canvas_t *c) { c->nmoves = 0; }

bool espix_canvas_damaged(const espix_canvas_t *c) { return c->ndamage > 0; }

void espix_canvas_set_photo(espix_canvas_t *c, espix_rect_t r,
                            espix_canvas_photo_jpeg_fn fn, void *ctx)
{
    c->photo     = rect_clip(c, r);
    c->photo_fn  = (c->photo.w > 0) ? fn : NULL;
    c->photo_ctx = ctx;
}

espix_rect_t espix_canvas_photo(const espix_canvas_t *c) { return c->photo; }

static espix_rect_t cursor_box(const espix_cursor_t *k)
{
    return k->shown ? (espix_rect_t){ k->x - k->hx, k->y - k->hy, k->w, k->h } : (espix_rect_t){ 0, 0, 0, 0 };
}

espix_rect_t espix_canvas_cursor(const espix_canvas_t *c) { return rect_clip(c, cursor_box(&c->cursor)); }

const espix_cursor_t *espix_canvas_cursor_get(const espix_canvas_t *c) { return &c->cursor; }

/* Where it was and where it is, for a backend that draws it into what it sends. */
static void cursor_changed(espix_canvas_t *c, espix_rect_t was)
{
    if (c->cursor_remote) {
        c->seq++;
        damage_notify();
        return;
    }
    const espix_rect_t now = espix_canvas_cursor(c);
    if (was.w > 0) {
        espix_canvas_damage(c, was);
    }
    if (now.w > 0) {
        espix_canvas_damage(c, now);
    }
}

void espix_canvas_cursor_shape(espix_canvas_t *c, int w, int h, int hx, int hy,
                               const espix_px_t *px, const uint8_t *mask)
{
    espix_cursor_t    *k   = &c->cursor;
    const espix_rect_t was = espix_canvas_cursor(c);

    k->w  = (w > ESPIX_CURSOR_W) ? ESPIX_CURSOR_W : w;
    k->h  = (h > ESPIX_CURSOR_H) ? ESPIX_CURSOR_H : h;
    k->hx = hx;
    k->hy = hy;
    for (int y = 0; y < k->h; y++) {
        memcpy(&k->px[y * k->w], &px[y * w], (size_t)k->w * sizeof(espix_px_t));
        memcpy(&k->mask[y * k->w], &mask[y * w], (size_t)k->w);
    }
    k->gen++;
    cursor_changed(c, was);
}

void espix_canvas_cursor_at(espix_canvas_t *c, int x, int y, bool shown)
{
    espix_cursor_t    *k   = &c->cursor;
    const espix_rect_t was = espix_canvas_cursor(c);

    if (k->x == x && k->y == y && k->shown == shown) {
        return;
    }
    k->gen  += (k->shown != shown);
    k->x     = x;
    k->y     = y;
    k->shown = shown;
    cursor_changed(c, was);
}

bool espix_canvas_cursor_is_remote(const espix_canvas_t *c) { return c->cursor_remote; }

void     espix_canvas_mark_full(espix_canvas_t *c)          { c->full_reads++; }
uint32_t espix_canvas_full_reads(const espix_canvas_t *c)   { return c->full_reads; }

void espix_canvas_cursor_remote(espix_canvas_t *c, bool on)
{
    if (c->cursor_remote != on) {
        c->cursor_remote = on;
        const espix_rect_t box = espix_canvas_cursor(c);
        if (box.w > 0) {
            espix_canvas_damage(c, box);
        }
    }
}

void espix_cursor_draw(const espix_cursor_t *k, espix_px_t *px, int stride, int x0, int y0, int w, int h)
{
    const espix_rect_t b = cursor_box(k);
    const int          xa = (b.x > x0) ? b.x : x0, xb = (b.x + b.w < x0 + w) ? b.x + b.w : x0 + w;
    const int          ya = (b.y > y0) ? b.y : y0, yb = (b.y + b.h < y0 + h) ? b.y + b.h : y0 + h;

    for (int y = ya; y < yb; y++) {
        const int sy = y - b.y;
        for (int x = xa; x < xb; x++) {
            const int i = sy * k->w + (x - b.x);
            if (k->mask[i]) {
                px[(size_t)(y - y0) * stride + (x - x0)] = k->px[i];
            }
        }
    }
}

size_t espix_canvas_photo_jpeg(const espix_canvas_t *c, uint8_t *out, size_t cap)
{
    return (c->photo_fn != NULL) ? c->photo_fn(c->photo_ctx, out, cap) : 0;
}

/*
 * One 2D-DMA user at a time (see espix_dma2d.h); also one PPA completion in flight. A binary
 * semaphore and a holder of its own, not a mutex: only a mutex's holder may give it, and a task
 * deleted holding one leaves later waiters walking its freed TCB.
 */
static SemaphoreHandle_t s_dma2d_lock;
static TaskHandle_t      s_dma2d_holder;
static portMUX_TYPE      s_dma2d_mux = portMUX_INITIALIZER_UNLOCKED;

bool espix_dma2d_take(TickType_t wait)
{
    if (s_dma2d_lock == NULL) {
        SemaphoreHandle_t m = xSemaphoreCreateBinary();
        if (m != NULL) {
            xSemaphoreGive(m);
        }
        portENTER_CRITICAL(&s_dma2d_mux);
        if (s_dma2d_lock == NULL) {
            s_dma2d_lock = m;
            m = NULL;
        }
        portEXIT_CRITICAL(&s_dma2d_mux);
        if (m != NULL) {
            vSemaphoreDelete(m);
        }
        if (s_dma2d_lock == NULL) {
            return false;
        }
    }
    if (xSemaphoreTake(s_dma2d_lock, wait) == pdTRUE) {
        s_dma2d_holder = xTaskGetCurrentTaskHandle();
        return true;
    }
    TaskHandle_t holder = s_dma2d_holder;
    espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA busy for %u ms: held by %s, wanted by %s",
               (unsigned)pdTICKS_TO_MS(wait), holder ? pcTaskGetName(holder) : "nobody", pcTaskGetName(NULL));
    return false;
}

void espix_dma2d_give(void)
{
    s_dma2d_holder = NULL;
    xSemaphoreGive(s_dma2d_lock);
}

void espix_display_task_gone(void *task)
{
    portENTER_CRITICAL(&s_dma2d_mux);
    const bool held = task != NULL && s_dma2d_holder == task;
    if (held) {
        s_dma2d_holder = NULL;
    }
    portEXIT_CRITICAL(&s_dma2d_mux);
    if (held) {
        xSemaphoreGive(s_dma2d_lock);
        espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA given back for a task deleted holding it");
    }
}

#if SOC_PPA_SUPPORTED
/*
 * PPA, for the two operations below.
 *
 * One client per operation, registered on first use: a client is bound to one
 * operation at registration and the two are independent. Blocking mode, because
 * the caller is whichever task is drawing and the driver has its own queue --
 * there is no espix task to add here and nothing to wait on.
 *
 * The driver does its own cache maintenance on both buffers, which is the part
 * that would otherwise be easy to get wrong: a CPU write to PSRAM is not
 * necessarily visible to a DMA engine until it has been written back.
 */
static ppa_client_handle_t s_ppa_fill;
static ppa_client_handle_t s_ppa_srm;

/*
 * Below this many pixels the loop wins, and it is measured rather than modelled.
 *
 * PPA costs a fixed ~57us per transaction -- descriptor setup, the DMA start and
 * waiting for completion -- against the loop's ~36ns per pixel and nothing else.
 * At 32x32 (1024 pixels) the accelerator runs at 0.55x the software rate; at
 * 64x64 (4096) it is 1.5x, and by 800x600 it is 4.8x. This sits between the two
 * measured points, and it is where most of what a desktop draws lives: a cursor,
 * a character cell, a small icon. Above it the accelerator is simply better, and
 * the gap widens with size because the software path has no fixed cost to amortise.
 */
#define PPA_MIN_PIXELS ESPIX_DISPLAY_ACCEL_MIN_PX

/* The benchmark's two columns, and nothing else: production never sets either. */
static bool s_sw_only;
static bool s_force_hw;

/* Past this a transaction is late; a full canvas takes ~20 ms. */
#define PPA_WAIT_MS 250

/*
 * A late transaction still owns the engine, so everything goes to software until it
 * completes -- then the PPA is back. One that never completes keeps it off for the boot.
 */
static volatile uint32_t s_ppa_pending;     /* submitted, and not yet completed */
static volatile bool     s_ppa_stalled;
static int64_t           s_ppa_stall_us;
static uint32_t          s_ppa_stalls;
static char              s_ppa_why[200];

static SemaphoreHandle_t s_ppa_done;

/* Outputs a late transaction may still write: kept until it completes, even once freed. */
#define PPA_QUARANTINE_MAX 4

static struct {
    void *p;
    bool  freed;
} s_ppa_quarantine[PPA_QUARANTINE_MAX];

static bool ppa_quarantined(const void *p)
{
    for (int i = 0; i < PPA_QUARANTINE_MAX; i++) {
        if (p != NULL && s_ppa_quarantine[i].p == p) {
            s_ppa_quarantine[i].freed = true;
            return true;
        }
    }
    return false;
}

static void ppa_quarantine(void *p)
{
    for (int i = 0; i < PPA_QUARANTINE_MAX; i++) {
        if (s_ppa_quarantine[i].p == NULL) {
            s_ppa_quarantine[i].p     = p;
            s_ppa_quarantine[i].freed = false;
            return;
        }
    }
}

/* The late transaction completed: what its owner freed meanwhile can go now. */
static void ppa_release_quarantine(void)
{
    for (int i = 0; i < PPA_QUARANTINE_MAX; i++) {
        if (s_ppa_quarantine[i].freed) {
            heap_caps_free(s_ppa_quarantine[i].p);
        }
        s_ppa_quarantine[i].p     = NULL;
        s_ppa_quarantine[i].freed = false;
    }
}

/* ISR context: the one transaction in flight is the one being waited for, or a late one. */
static bool IRAM_ATTR ppa_on_done(ppa_client_handle_t client,
                                  ppa_event_data_t *edata, void *user)
{
    (void)client;
    (void)edata;
    (void)user;

    BaseType_t woken = pdFALSE;

    s_ppa_pending = 0;
    xSemaphoreGiveFromISR(s_ppa_done, &woken);
    return woken == pdTRUE;
}

/* The driver's own rule: a cache line of whichever memory the buffer is in. */
static bool ppa_aligned(const void *p)
{
    static size_t ext, in;

    if (ext == 0) {
        if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &ext) != ESP_OK || ext == 0) {
            ext = BUF_ALIGN;
        }
        if (esp_cache_get_alignment(MALLOC_CAP_INTERNAL, &in) != ESP_OK || in == 0) {
            in = 4;
        }
    }
    const size_t a = esp_ptr_external_ram(p) ? ext : in;
    return ((uintptr_t)p & (a - 1)) == 0;
}

static bool ppa_ready(ppa_operation_t op, ppa_client_handle_t *client)
{
    if (*client != NULL) {
        return true;
    }
    if (s_ppa_done == NULL) {
        s_ppa_done = xSemaphoreCreateBinary();
        if (s_ppa_done == NULL) {
            return false;
        }
    }
    const ppa_client_config_t cfg = {
        .oper_type             = op,
        .max_pending_trans_num = 1,
    };
    if (ppa_register_client(&cfg, client) != ESP_OK) {
        *client = NULL;
        return false;
    }
    const ppa_event_callbacks_t cbs = { .on_trans_done = ppa_on_done };
    if (ppa_client_register_event_callbacks(*client, &cbs) != ESP_OK) {
        (void)ppa_unregister_client(*client);
        *client = NULL;
        return false;
    }
    return true;
}

static bool ppa_lock_take(void)
{
    return espix_dma2d_take(pdMS_TO_TICKS(2 * PPA_WAIT_MS));
}

static void ppa_lock_give(void)
{
    espix_dma2d_give();
}

/* What a lost transaction was, from its config: only built when one is lost. */
static void ppa_describe(bool fill, const void *cfg)
{
    if (fill) {
        const ppa_fill_oper_config_t *f = cfg;
        snprintf(s_ppa_why, sizeof(s_ppa_why),
                 "fill %ux%u at %u,%u of %ux%u @%p",
                 (unsigned)f->fill_block_w, (unsigned)f->fill_block_h,
                 (unsigned)f->out.block_offset_x, (unsigned)f->out.block_offset_y,
                 (unsigned)f->out.pic_w, (unsigned)f->out.pic_h, f->out.buffer);
        return;
    }
    const ppa_srm_oper_config_t *m = cfg;
    snprintf(s_ppa_why, sizeof(s_ppa_why),
             "srm %ux%u from %u,%u of %ux%u @%p to %u,%u of %ux%u @%p",
             (unsigned)m->in.block_w, (unsigned)m->in.block_h,
             (unsigned)m->in.block_offset_x, (unsigned)m->in.block_offset_y,
             (unsigned)m->in.pic_w, (unsigned)m->in.pic_h, m->in.buffer,
             (unsigned)m->out.block_offset_x, (unsigned)m->out.block_offset_y,
             (unsigned)m->out.pic_w, (unsigned)m->out.pic_h, m->out.buffer);
}

/* Under the arbiter: false while a late transaction is still out, and back once it is in. */
static bool ppa_in_service(void)
{
    if (!s_ppa_stalled) {
        return true;
    }
    if (s_ppa_pending != 0) {
        return false;
    }
    s_ppa_stalled = false;
    ppa_release_quarantine();
    espix_klog(ESPIX_KLOG_WARN, TAG, "PPA back after %lld ms: the late %s completed",
               (long long)((esp_timer_get_time() - s_ppa_stall_us) / 1000), s_ppa_why);
    return true;
}

/* Queue one operation and wait for it; false means do it in software. */
static bool ppa_run(ppa_client_handle_t client, bool fill, const void *cfg,
                    void *dst)
{
    if (s_ppa_stalled && s_ppa_pending != 0) {
        return false;
    }
    if (!ppa_lock_take()) {
        return false;
    }
    if (!ppa_in_service()) {
        ppa_lock_give();
        return false;
    }

    (void)xSemaphoreTake(s_ppa_done, 0);
    s_ppa_pending = 1;
    const esp_err_t err = fill ? ppa_do_fill(client, cfg)
                               : ppa_do_scale_rotate_mirror(client, cfg);
    bool ok = false;

    if (err != ESP_OK) {
        s_ppa_pending = 0;
    } else {
        ok = xSemaphoreTake(s_ppa_done, pdMS_TO_TICKS(PPA_WAIT_MS)) == pdTRUE;
        if (!ok && s_ppa_pending != 0) {
            s_ppa_stalled  = true;
            s_ppa_stall_us = esp_timer_get_time();
            s_ppa_stalls++;
            ppa_quarantine(dst);
            ppa_describe(fill, cfg);
            espix_klog(ESPIX_KLOG_ERROR, TAG, "PPA %s did not complete in %d ms; "
                       "software until it does", s_ppa_why, PPA_WAIT_MS);
        } else if (!ok) {
            ok = true;                  /* completed between the timeout and the check */
        }
    }
    ppa_lock_give();
    return ok;
}

/*
 * The fill colour is taken as RGB888, not as the raw RGB565 the buffer holds.
 *
 * `fill_color_val` is documented as "a raw 32-bit value, the interpretation
 * depends on fill_cm", which reads as though RGB565 means an RGB565 word. It
 * does not: the hardware takes the value as 0x00RRGGBB and converts. The tell
 * was 0xABCD landing as 0x0559 -- R=0, G=0xAB, B=0xCD in RGB565 is exactly
 * 0x0559, so the upper byte was being read as red.
 *
 * The high bits are replicated rather than zero-extended so the round trip is
 * exact: 0xABCD comes back as 0xABCD and not as the nearest colour.
 */
static uint32_t rgb565_to_rgb888(espix_px_t v)
{
    const uint32_t r = (uint32_t)(v >> 11) & 0x1F;
    const uint32_t g = (uint32_t)(v >> 5)  & 0x3F;
    const uint32_t b = (uint32_t)v         & 0x1F;

    return (((r << 3) | (r >> 2)) << 16) |
           (((g << 2) | (g >> 4)) << 8)  |
            ((b << 3) | (b >> 2));
}

static bool ppa_fill_rect(espix_px_t *px, int w, int h, int stride,
                          espix_rect_t r, espix_px_t v)
{
    /* pic_w is the pitch, so a padded stride cannot be described. */
    if (s_sw_only || stride != w || r.w <= 0 || r.h <= 0) {
        return false;
    }
    /* "out.buffer and out.buffer_size must be aligned to the cache line". */
    if (!ppa_aligned(px)) {
        return false;
    }
    if (!s_force_hw && r.w * r.h < PPA_MIN_PIXELS) {
        return false;
    }
    if (!ppa_ready(PPA_OPERATION_FILL, &s_ppa_fill)) {
        return false;
    }

    const ppa_fill_oper_config_t cfg = {
        .out = {
            .buffer         = px,
            .buffer_size    = (uint32_t)buf_size(w, h),
            .pic_w          = (uint32_t)w,
            .pic_h          = (uint32_t)h,
            .block_offset_x = (uint32_t)r.x,
            .block_offset_y = (uint32_t)r.y,
            .fill_cm        = PPA_FILL_COLOR_MODE_RGB565,
        },
        .fill_block_w   = (uint32_t)r.w,
        .fill_block_h   = (uint32_t)r.h,
        .fill_color_val = rgb565_to_rgb888(v),
        .mode           = PPA_TRANS_MODE_NON_BLOCKING,
    };
    return ppa_run(s_ppa_fill, true, &cfg, px);
}

/* Block to block, by offsets within each picture (never a moved pointer); sph: source height. */
static bool ppa_blit_rect(espix_px_t *dst, int dw, int dh, int dstride,
                          int dx, int dy,
                          const espix_px_t *src, int sx, int sy,
                          int sw, int sh, int sstride, int sph)
{
    if (s_sw_only || dstride != dw || sw <= 0 || sh <= 0) {
        return false;
    }
    if (!s_force_hw && sw * sh < PPA_MIN_PIXELS) {
        return false;
    }
    /* PPA does not clip; the loop does. */
    if (dx < 0 || dy < 0 || dx + sw > dw || dy + sh > dh
        || sx < 0 || sy < 0 || sx + sw > sstride || sy + sh > sph) {
        return false;
    }
    if (!ppa_aligned(src) || !ppa_aligned(dst)) {
        return false;
    }
    if (!ppa_ready(PPA_OPERATION_SRM, &s_ppa_srm)) {
        return false;
    }

    const ppa_srm_oper_config_t cfg = {
        .in = {
            .buffer         = src,
            .pic_w          = (uint32_t)sstride,
            .pic_h          = (uint32_t)sph,
            .block_w        = (uint32_t)sw,
            .block_h        = (uint32_t)sh,
            .block_offset_x = (uint32_t)sx,
            .block_offset_y = (uint32_t)sy,
            .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer         = dst,
            .buffer_size    = (uint32_t)buf_size(dw, dh),
            .pic_w          = (uint32_t)dw,
            .pic_h          = (uint32_t)dh,
            .block_offset_x = (uint32_t)dx,
            .block_offset_y = (uint32_t)dy,
            .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x        = 1.0f,
        .scale_y        = 1.0f,
        .mode           = PPA_TRANS_MODE_NON_BLOCKING,
    };
    return ppa_run(s_ppa_srm, false, &cfg, dst);
}

/* A stretch of a scaled axis: `n` pixels from `src` become `m` from `dst`, by k/16. */
typedef struct {
    int src, dst, n, m, k;
} ppa_run_t;

/* Parts an axis is made of, at most, and the runs they come to. */
#define PPA_PARTS 5
#define PPA_RUNS  (2 * PPA_PARTS + 1)

/*
 * The PPA scales by sixteenths and leaves out what a size in between needs more. So that is made of runs at the step
 * below it and at the one above, of 16-pixel blocks, which any step makes whole. The larger step is in the middle of
 * every 256 pixels, which keeps all of it within two pixels of its place, four in a strong reduction.
 */
static int ppa_scale_runs(int from, int to, ppa_run_t out[PPA_RUNS])
{
    int k = to * 16 / from;
    if (from * k / 16 != to && from * (k + 1) / 16 == to) {
        k++;
    }
    const int up = to - from * k / 16, blocks = from / 16;
    const int parts = (up > 0) ? MIN((from + 255) / 256, PPA_PARTS) : 1;
    int n = 0;
    for (int p = 0, done = 0; p < parts; p++) {
        const int end   = blocks * (p + 1) / parts;
        const int large = (up > 0) ? up * end / blocks - up * done / blocks : 0, small = end - done - large;
        const int len[3] = { small / 2, large, small - small / 2 };
        for (int i = 0; i < 3; i++) {
            const int step = (i == 1) ? k + 1 : k;
            const int px   = len[i] * 16 + ((i == 2 && p == parts - 1) ? from % 16 : 0);
            if (n > 0 && out[n - 1].k == step) {
                out[n - 1].n += px;
            } else if (px > 0) {
                out[n++] = (ppa_run_t){ .n = px, .k = step };
            }
        }
        done = end;
    }
    int made = 0;
    for (int i = 0, src = 0, dst = 0; i < n; i++) {
        ppa_run_t r = out[i];
        r.src = src, r.dst = dst, r.m = r.n * r.k / 16;
        src += r.n, dst += r.m;
        if (r.m > 0) {
            out[made++] = r;
        }
    }
    return made;
}

static bool ppa_scale_rect(espix_px_t *dst, int dw, int dh,
                           const espix_px_t *src, int sw, int sh, espix_fmt_t src_fmt)
{
    if (s_sw_only || sw <= 0 || sh <= 0) {
        return false;
    }
    if (!s_force_hw && sw * sh < PPA_MIN_PIXELS) {
        return false;
    }
    if (!ppa_aligned(src) || !ppa_aligned(dst)) {
        return false;
    }
    if (!ppa_ready(PPA_OPERATION_SRM, &s_ppa_srm)) {
        return false;
    }

    ppa_run_t xs[PPA_RUNS], ys[PPA_RUNS];
    const int nx = ppa_scale_runs(sw, dw, xs), ny = ppa_scale_runs(sh, dh, ys);

    for (int i = 0; i < nx * ny; i++) {
        const ppa_run_t *const x = &xs[i % nx], *const y = &ys[i / nx];
        const ppa_srm_oper_config_t cfg = {
            .in = {
                .buffer         = src,
                .pic_w          = (uint32_t)sw,
                .pic_h          = (uint32_t)sh,
                .block_w        = (uint32_t)x->n,
                .block_h        = (uint32_t)y->n,
                .block_offset_x = (uint32_t)x->src,
                .block_offset_y = (uint32_t)y->src,
                .srm_cm         = (src_fmt == ESPIX_FMT_XRGB8888) ? PPA_SRM_COLOR_MODE_ARGB8888
                                                                 : PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer         = dst,
                .buffer_size    = (uint32_t)buf_size(dw, dh),
                .pic_w          = (uint32_t)dw,
                .pic_h          = (uint32_t)dh,
                .block_offset_x = (uint32_t)x->dst,
                .block_offset_y = (uint32_t)y->dst,
                .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
            .scale_x        = (float)x->k / 16,
            .scale_y        = (float)y->k / 16,
            .mode           = PPA_TRANS_MODE_NON_BLOCKING,
        };
        if (!ppa_run(s_ppa_srm, false, &cfg, dst)) {
            return false;
        }
    }
    return nx > 0 && ny > 0;
}

/* RGB565 -> ARGB8888 in one transaction: the benchmark's conversion row. */
static bool ppa_convert_rect(const espix_px_t *src, int w, int h, void *dst)
{
    if (s_sw_only || w <= 0 || h <= 0) {
        return false;
    }
    if (((uintptr_t)src & (BUF_ALIGN - 1)) != 0 ||
        ((uintptr_t)dst & (BUF_ALIGN - 1)) != 0 ||
        (((size_t)w * h * 4) & (BUF_ALIGN - 1)) != 0) {
        return false;
    }
    if (!ppa_ready(PPA_OPERATION_SRM, &s_ppa_srm)) {
        return false;
    }

    const ppa_srm_oper_config_t cfg = {
        .in = {
            .buffer         = src,
            .pic_w          = (uint32_t)w,
            .pic_h          = (uint32_t)h,
            .block_w        = (uint32_t)w,
            .block_h        = (uint32_t)h,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer         = dst,
            .buffer_size    = (uint32_t)((size_t)w * h * 4),
            .pic_w          = (uint32_t)w,
            .pic_h          = (uint32_t)h,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm         = PPA_SRM_COLOR_MODE_ARGB8888,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x        = 1.0f,
        .scale_y        = 1.0f,
        .mode           = PPA_TRANS_MODE_NON_BLOCKING,
    };
    return ppa_run(s_ppa_srm, false, &cfg, dst);
}

/* The conversion as a benchmark row: software expansion against PPA SRM. */
static uint32_t bench_convert_run(const espix_px_t *src, uint32_t *dst,
                                  int w, int h, uint32_t iters, bool hw)
{
    const size_t  n  = (size_t)w * h;
    const int64_t t0 = esp_timer_get_time();

    for (uint32_t i = 0; i < iters; i++) {
        if (hw) {
            (void)ppa_convert_rect(src, w, h, dst);
        } else {
            for (size_t p = 0; p < n; p++) {
                dst[p] = rgb565_to_rgb888(src[p]);
            }
        }
    }
    return (uint32_t)(esp_timer_get_time() - t0);
}

static bool bench_convert_verify(const espix_px_t *src, uint32_t *dst, int w, int h)
{
    const size_t n   = (size_t)w * h;
    uint32_t    *ref = buf_alloc(n * 4);
    if (ref == NULL) {
        return false;
    }

    for (size_t p = 0; p < n; p++) {
        ref[p] = rgb565_to_rgb888(src[p]);
    }

    bool ok    = ppa_convert_rect(src, w, h, dst);
    int  worst = 0;
    for (size_t p = 0; p < n && ok; p++) {
        /*
         * PPA expands 565 as (v << 3), where the software path replicates the
         * top bits -- (v << 3) | (v >> 2). The two differ by up to 7 in the low
         * bits of a channel, which is a rounding difference rather than a wrong
         * pixel; anything larger is a real mismatch.
         */
        const uint32_t a = dst[p], b = ref[p];
        int d = (int)((a >> 16) & 0xFF) - (int)((b >> 16) & 0xFF);
        if (d < 0) { d = -d; }
        int dg = (int)((a >> 8) & 0xFF) - (int)((b >> 8) & 0xFF);
        if (dg < 0) { dg = -dg; }
        int db = (int)(a & 0xFF) - (int)(b & 0xFF);
        if (db < 0) { db = -db; }
        if (dg > d) { d = dg; }
        if (db > d) { d = db; }

        if (d > 8) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "bench: PPA convert wrote %08x at %u, wanted %08x",
                       (unsigned)a, (unsigned)p, (unsigned)b);
            ok = false;
        }
        if (d > worst) { worst = d; }
    }
    if (ok && worst > 0) {
        espix_klog(ESPIX_KLOG_INFO, TAG,
                   "bench: PPA convert rounds by up to %d/255 (no low-bit "
                   "replication)", worst);
    }
    heap_caps_free(ref);
    return ok;
}

const char *espix_display_accel_fault(void)
{
    static char line[sizeof(s_ppa_why) + 64];

    if (s_ppa_stalled && s_ppa_pending != 0) {
        snprintf(line, sizeof(line), "waiting %lld s for a late %s",
                 (long long)((esp_timer_get_time() - s_ppa_stall_us) / 1000000), s_ppa_why);
        return line;
    }
    if (s_ppa_stalls > 0) {
        snprintf(line, sizeof(line), "%u late this boot, the last %s", (unsigned)s_ppa_stalls, s_ppa_why);
        return line;
    }
    return NULL;
}

/* A pattern no two neighbouring pixels share, so an offset error shows. */
static espix_px_t stress_px(int x, int y)
{
    return (espix_px_t)(x * 7 + y * 131 + ((x ^ y) << 5));
}

static uint32_t stress_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

/* One blit through the PPA, then every destination pixel checked. */
/* The old input description: a picture that ends where the block does. */
static bool s_stress_tight;

static bool stress_one(espix_px_t *dst, int dw, int dh, espix_px_t *src,
                       int sw, int sh, int bx, int by, int bw, int bhh,
                       int dx, int dy, char *out, size_t len, size_t *at)
{
    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            src[(size_t)y * sw + x] = stress_px(x, y);
        }
    }
    for (int i = 0; i < dw * dh; i++) {
        dst[i] = 0xF81F;
    }
    s_force_hw = true;
    const bool hw = ppa_blit_rect(dst, dw, dh, dw, dx, dy, src, bx, by, bw, bhh,
                                  sw, s_stress_tight ? by + bhh : sh);
    s_force_hw = false;

    bool ok = hw;
    for (int y = 0; y < bhh && ok; y++) {
        for (int x = 0; x < bw; x++) {
            if (dst[(size_t)(dy + y) * dw + dx + x] != stress_px(bx + x, by + y)) {
                ok = false;
                break;
            }
        }
    }
    if (!ok && *at < len) {
        *at += (size_t)snprintf(out + *at, len - *at,
                                "%s: %dx%d from %d,%d of %dx%d to %d,%d of %dx%d\n",
                                hw ? "wrong pixels" : (s_ppa_stalled ? "LATE" : "refused"),
                                bw, bhh, bx, by, sw, sh, dx, dy, dw, dh);
    }
    return ok;
}

int espix_display_ppa_stress(int iters, bool tight, char *out, size_t len)
{
    size_t at = 0;
    int    bad = 0;

    if (out == NULL || len == 0) {
        return -1;
    }
    s_stress_tight = tight;
    out[0] = '\0';

    espix_surface_t *src = espix_surface_new(1024, 768);
    espix_surface_t *dst = espix_surface_new(1024, 768);
    if (src == NULL || dst == NULL) {
        espix_surface_free(src);
        espix_surface_free(dst);
        snprintf(out, len, "no memory for two 1024x768 surfaces\n");
        return -1;
    }
    espix_px_t *sp = espix_surface_pixels(src);
    espix_px_t *dp = espix_surface_pixels(dst);

    /* The hang the coredump caught: a 620x440 window's title strip. */
    if (!stress_one(dp, 1024, 768, sp, 620, 440, 0, 0, 620, 18, 100, 60,
                    out, len, &at)) {
        bad++;
    }

    uint32_t seed = 0x5EED1234u;
    int      run  = 0;

    for (; run < iters && !s_ppa_stalled; run++) {
        const int sw = 64 + (int)(stress_rand(&seed) % 961);
        const int sh = 32 + (int)(stress_rand(&seed) % 737);
        const int bw = 1 + (int)(stress_rand(&seed) % (uint32_t)sw);
        const int bh = 1 + (int)(stress_rand(&seed) % (uint32_t)sh);
        const int bx = (int)(stress_rand(&seed) % (uint32_t)(sw - bw + 1));
        const int by = (int)(stress_rand(&seed) % (uint32_t)(sh - bh + 1));
        const int dx = (int)(stress_rand(&seed) % (uint32_t)(1024 - bw + 1));
        const int dy = (int)(stress_rand(&seed) % (uint32_t)(768 - bh + 1));

        if (bw * bh < PPA_MIN_PIXELS) {
            continue;
        }
        if (!stress_one(dp, 1024, 768, sp, sw, sh, bx, by, bw, bh, dx, dy,
                        out, len, &at)) {
            bad++;
        }
    }

    if (at < len) {
        snprintf(out + at, len - at, "%d random blits, %d failed%s%s\n", run, bad,
                 s_ppa_stalled ? "; accelerator waiting: " : "",
                 s_ppa_stalled ? s_ppa_why : "");
    }
    espix_surface_free(src);
    espix_surface_free(dst);
    return bad;
}

/* ---- DMA2D: PPA and the JPEG codec, side by side or one at a time ---- */

typedef struct {
    volatile bool stop;
    volatile uint32_t ppa, jpeg;
    volatile int  failed;
    SemaphoreHandle_t done;
} dmatest_t;

static void dmatest_ppa_step(espix_surface_t *a, espix_surface_t *b, uint32_t *seed)
{
    const int bw = 64 + (int)(stress_rand(seed) % 512);
    const int bh = 32 + (int)(stress_rand(seed) % 256);
    const int dx = (int)(stress_rand(seed) % (uint32_t)(1024 - bw));
    const int dy = (int)(stress_rand(seed) % (uint32_t)(768 - bh));

    (void)ppa_blit_rect(espix_surface_pixels(b), 1024, 768, 1024, dx, dy,
                        espix_surface_pixels(a), 0, 0, bw, bh, 1024, 768);
    espix_surface_fill(b, (espix_rect_t){ dy % 400, dx % 300, bw, bh },
                       (espix_px_t)stress_rand(seed));
}

/* Encode a 640x480 picture, decode it back: both directions of the codec. */
static bool dmatest_jpeg_step(espix_surface_t *pic, espix_surface_t *back,
                              uint8_t *jbuf, size_t cap)
{
    espix_px_t *in = espix_display_jpeg_input(640 * 480);
    if (in == NULL) {
        return false;
    }
    memcpy(in, espix_surface_pixels(pic), 640 * 480 * sizeof(espix_px_t));
    const size_t n = espix_display_jpeg_encode(640, 480, 60, jbuf, cap);
    return n > 0 && espix_image_jpeg_into(back, jbuf, n) == ESP_OK;
}

static void dmatest_ppa_task(void *arg)
{
    dmatest_t       *t = arg;
    espix_surface_t *a = espix_surface_new(1024, 768);
    espix_surface_t *b = espix_surface_new(1024, 768);
    uint32_t         seed = 0xC0FFEEu;

    while (a != NULL && b != NULL && !t->stop && !s_ppa_stalled) {
        dmatest_ppa_step(a, b, &seed);
        t->ppa++;
    }
    espix_surface_free(a);
    espix_surface_free(b);
    xSemaphoreGive(t->done);
    vTaskDelete(NULL);
}

int espix_display_dma_stress(int secs, bool serial, char *out, size_t len)
{
    dmatest_t t = { 0 };
    espix_surface_t *pic  = espix_surface_new(640, 480);
    espix_surface_t *back = espix_surface_new(640, 480);
    const size_t     cap  = 640 * 480 * 2 + 1024;
    uint8_t         *jbuf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    espix_surface_t *a = serial ? espix_surface_new(1024, 768) : NULL;
    espix_surface_t *b = serial ? espix_surface_new(1024, 768) : NULL;
    uint32_t         seed = 0xBEEFu;

    t.done = xSemaphoreCreateBinary();
    if (pic == NULL || back == NULL || jbuf == NULL || t.done == NULL
        || (serial && (a == NULL || b == NULL))) {
        snprintf(out, len, "no memory\n");
        goto done;
    }
    for (int i = 0; i < 640 * 480; i++) {
        espix_surface_pixels(pic)[i] = stress_px(i % 640, i / 640);
    }

    if (!serial && xTaskCreatePinnedToCore(dmatest_ppa_task, "dmatest", 4096, &t, 3,
                                           NULL, tskNO_AFFINITY) != pdPASS) {
        snprintf(out, len, "no task\n");
        goto done;
    }

    const int64_t end = esp_timer_get_time() + (int64_t)secs * 1000000;
    while (esp_timer_get_time() < end && !s_ppa_stalled) {
        if (serial) {
            dmatest_ppa_step(a, b, &seed);
            t.ppa++;
        }
        if (!dmatest_jpeg_step(pic, back, jbuf, cap)) {
            t.failed++;
        }
        t.jpeg++;
    }
    t.stop = true;
    if (!serial) {
        (void)xSemaphoreTake(t.done, pdMS_TO_TICKS(2000));
    }
    snprintf(out, len, "%s: %u PPA steps, %u JPEG round trips (%d failed)%s%s\n",
             serial ? "serial" : "concurrent", (unsigned)t.ppa, (unsigned)t.jpeg,
             t.failed, s_ppa_stalled ? "; accelerator waiting: " : "",
             s_ppa_stalled ? s_ppa_why : "");
done:
    espix_surface_free(pic);
    espix_surface_free(back);
    espix_surface_free(a);
    espix_surface_free(b);
    heap_caps_free(jbuf);
    if (t.done != NULL) {
        vSemaphoreDelete(t.done);
    }
    return t.failed;
}
#else
static bool s_sw_only;      /* unused without an accelerator, but harmless */

static bool ppa_quarantined(const void *p)
{
    (void)p;
    return false;
}

const char *espix_display_accel_fault(void)
{
    return NULL;
}

int espix_display_dma_stress(int secs, bool serial, char *out, size_t len)
{
    (void)secs;
    (void)serial;
    if (out != NULL && len > 0) {
        snprintf(out, len, "no PPA on this target\n");
    }
    return -1;
}

int espix_display_ppa_stress(int iters, bool tight, char *out, size_t len)
{
    (void)iters;
    (void)tight;
    if (out != NULL && len > 0) {
        snprintf(out, len, "no PPA on this target\n");
    }
    return -1;
}
#endif  /* SOC_PPA_SUPPORTED */

/* Always copies; true when the PPA did it. dst is a dw x dh picture of >= buf_size(dw, dh) bytes. */
bool espix_canvas_copy_rect(const espix_canvas_t *c, espix_rect_t r,
                            espix_px_t *dst, int dw, int dh, int dstride,
                            int dx, int dy)
{
    if (c == NULL || c->px == NULL || dst == NULL || r.w <= 0 || r.h <= 0) {
        return false;
    }

#if SOC_PPA_SUPPORTED
    if (ppa_blit_rect(dst, dw, dh, dstride, dx, dy,
                      c->px, r.x, r.y, r.w, r.h, c->w, c->h)) {
        return true;
    }
#else
    (void)dw; (void)dh;
#endif

    for (int y = 0; y < r.h; y++) {
        memcpy(dst + (size_t)(dy + y) * dstride + dx,
               c->px + (size_t)(r.y + y) * c->w + r.x,
               (size_t)r.w * sizeof(espix_px_t));
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

/*
 * The two operations an accelerator can do, and the software that stands in for
 * each.
 *
 * This is the seam the surface design exists for. `op_fill` and `op_blit` are
 * what PPA FILL and PPA SRM or 2D-DMA replace, and the CPU loop underneath is
 * not a fallback in the apologetic sense -- it is the S3's only implementation,
 * since the S3 has none of those blocks, and every target keeps it so the two
 * can be measured against each other on one board rather than across two.
 *
 * Both take the destination as pixels and geometry rather than as a canvas or a
 * surface, because both are called with either.
 */
/* One row of one colour, two pixels per store once the row is word aligned. */
static void px_fill_row(espix_px_t *row, int n, espix_px_t v)
{
    if (n > 0 && ((uintptr_t)row & 2) != 0) {
        *row++ = v;
        n--;
    }

    uint32_t      *w2 = (uint32_t *)row;
    const uint32_t vv = (uint32_t)v | ((uint32_t)v << 16);

    for (int i = 0; i < n / 2; i++) {
        w2[i] = vv;
    }
    if (n & 1) {
        row[n - 1] = v;
    }
}

static void op_fill(espix_px_t *px, int w, int h, int stride, espix_rect_t r,
                    espix_px_t v)
{
    r = rect_clip_wh(r, w, h);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }

#if SOC_PPA_SUPPORTED
    if (ppa_fill_rect(px, w, h, stride, r, v)) {
        return;
    }
#endif
    for (int y = 0; y < r.h; y++) {
        px_fill_row(px + (size_t)(r.y + y) * stride + r.x, r.w, v);
    }
}

bool espix_display_accel_fill(espix_px_t *px, int w, int h, espix_rect_t r, espix_px_t v)
{
#if SOC_PPA_SUPPORTED
    r = rect_clip_wh(r, w, h);
    return px != NULL && r.w > 0 && r.h > 0 && ppa_fill_rect(px, w, h, w, r, v);
#else
    (void)px; (void)w; (void)h; (void)r; (void)v;
    return false;
#endif
}

/* src_ph is the source picture's height; the software path clips once and copies rows. */
static void op_blit(espix_px_t *px, int w, int h, int stride,
                    int dst_x, int dst_y,
                    const espix_px_t *src, int src_x, int src_y,
                    int src_w, int src_h, int src_stride, int src_ph)
{
#if SOC_PPA_SUPPORTED
    if (ppa_blit_rect(px, w, h, stride, dst_x, dst_y, src, src_x, src_y,
                      src_w, src_h, src_stride, src_ph)) {
        return;
    }
#else
    (void)src_ph;
#endif
    int x0 = 0, y0 = 0, x1 = src_w, y1 = src_h;

    if (dst_x < 0)          { x0 = -dst_x; }
    if (dst_y < 0)          { y0 = -dst_y; }
    if (dst_x + x1 > w)     { x1 = w - dst_x; }
    if (dst_y + y1 > h)     { y1 = h - dst_y; }
    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    for (int y = y0; y < y1; y++) {
        memcpy(px + (size_t)(dst_y + y) * stride + dst_x + x0,
               src + (size_t)(src_y + y) * src_stride + src_x + x0,
               (size_t)(x1 - x0) * sizeof(espix_px_t));
    }
}

/* Text is glyph work, not a copy: there is nothing here for an accelerator. */
static void px_text(espix_px_t *px, int w, int h, int stride, int x, int y,
                    const char *s, espix_px_t fg, espix_px_t bg)
{
    for (; *s != '\0'; s++, x += 8) {
        unsigned ch = (unsigned char)*s;
        if (ch > 127) {
            ch = '?';
        }
        const unsigned char *glyph = espix_font8x8[ch];
        for (int row = 0; row < 8; row++) {
            const int cy = y + row;
            if (cy < 0 || cy >= h) {
                continue;
            }
            for (int col = 0; col < 8; col++) {
                const int cx = x + col;
                if (cx < 0 || cx >= w) {
                    continue;
                }
                px[(size_t)cy * stride + cx] =
                    (glyph[row] & (1u << col)) ? fg : bg;
            }
        }
    }
}

static void px_outline(espix_px_t *px, int w, int h, int stride, espix_rect_t r,
                       espix_px_t v)
{
    op_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y, r.w, 1 }, v);
    op_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y + r.h - 1, r.w, 1 }, v);
    op_fill(px, w, h, stride, (espix_rect_t){ r.x, r.y, 1, r.h }, v);
    op_fill(px, w, h, stride, (espix_rect_t){ r.x + r.w - 1, r.y, 1, r.h }, v);
}

void espix_canvas_fill(espix_canvas_t *c, espix_rect_t r, espix_px_t px)
{
    r = rect_clip(c, r);
    op_fill(c->px, c->w, c->h, c->w, r, px);
    espix_canvas_damage(c, r);
}

void espix_canvas_blit(espix_canvas_t *c, int dst_x, int dst_y,
                       const espix_px_t *src, int src_w, int src_h, int src_stride)
{
    op_blit(c->px, c->w, c->h, c->w, dst_x, dst_y, src, 0, 0, src_w, src_h,
            src_stride, src_h);
    espix_canvas_damage(c, (espix_rect_t){ dst_x, dst_y, src_w, src_h });
}

void espix_canvas_outline(espix_canvas_t *c, espix_rect_t r, espix_px_t px)
{
    px_outline(c->px, c->w, c->h, c->w, r, px);
    espix_canvas_damage(c, r);
}

void espix_canvas_text(espix_canvas_t *c, int x, int y, const char *s,
                       espix_px_t fg, espix_px_t bg)
{
    const int x0 = x;

    px_text(c->px, c->w, c->h, c->w, x, y, s, fg, bg);
    for (; *s != '\0'; s++) {
        x += 8;
    }

    espix_canvas_damage(c, (espix_rect_t){ x0, y, x - x0, 8 });
}

const uint8_t *espix_font16(uint32_t cp, bool bold)
{
    int lo = 0, hi = ESPIX_FONT16_GLYPHS - 1;

    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (espix_font16_cps[mid] == cp) {
            return bold ? espix_font16_bold[mid] : espix_font16_regular[mid];
        }
        if (espix_font16_cps[mid] < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return NULL;
}

void espix_canvas_cells16(espix_canvas_t *c, int x, int y, int n, const uint8_t *const *glyphs,
                          const espix_px_t *fg, const espix_px_t *bg)
{
    if (c == NULL || c->px == NULL || n <= 0 || y < 0 || y + 16 > c->h || x < 0) {
        return;
    }
    if (x + n * 8 > c->w) {
        n = (c->w - x) / 8;
    }
    for (int r = 0; r < 16; r++) {
        espix_px_t *row = c->px + (size_t)(y + r) * c->w + x;

        for (int i = 0; i < n; i++, row += 8) {
            const uint8_t bits = (glyphs[i] != NULL) ? glyphs[i][r] : 0;
            for (int b = 0; b < 8; b++) {
                row[b] = (bits & (0x80 >> b)) ? fg[i] : bg[i];
            }
        }
    }
    espix_canvas_damage(c, (espix_rect_t){ x, y, n * 8, 16 });
}

void espix_canvas_blit_surface_rect(espix_canvas_t *c, int x, int y,
                                    const espix_surface_t *s, espix_rect_t r)
{
    if (s == NULL || s->px == NULL) {
        return;
    }
    r = rect_clip_wh(r, s->w, s->h);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }

    /*
     * The offset goes in as an offset, not into the pointer. PPA takes the input
     * buffer's alignment on trust, so a pointer moved by an odd number of pixels
     * is read unaligned and comes back as garbage -- which looked like a window
     * being eaten by the one dragged over it.
     */
    op_blit(c->px, c->w, c->h, c->w, x + r.x, y + r.y,
            s->px, r.x, r.y, r.w, r.h, s->stride, s->h);
    espix_canvas_damage(c, (espix_rect_t){ x + r.x, y + r.y, r.w, r.h });
}

void espix_canvas_blit_surface(espix_canvas_t *c, int x, int y,
                               const espix_surface_t *s)
{
    if (s == NULL) {
        return;
    }
    espix_canvas_blit_surface_rect(c, x, y, s,
                                   (espix_rect_t){ 0, 0, s->w, s->h });
}

/* Defined with the surface scaler below; this is the canvas's entry to it. */
static void sw_scale_fmt(espix_px_t *dst, int dw, int dh,
                         const uint8_t *src, int sw, int sh, espix_fmt_t fmt);

void espix_canvas_scale_surface(espix_canvas_t *c, const espix_surface_t *s)
{
    if (c == NULL || s == NULL || s->w <= 0 || s->h <= 0) {
        return;
    }

#if SOC_PPA_SUPPORTED
    if (ppa_scale_rect(c->px, c->w, c->h, s->px, s->w, s->h, s->fmt)) {
        espix_canvas_damage(c, (espix_rect_t){ 0, 0, c->w, c->h });
        return;
    }
#endif
    sw_scale_fmt(c->px, c->w, c->h, (const uint8_t *)s->px, s->w, s->h, s->fmt);
    espix_canvas_damage(c, (espix_rect_t){ 0, 0, c->w, c->h });
}

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

static espix_surface_t *surface_new(int w, int h, espix_fmt_t fmt, size_t align)
{
    if (w <= 0 || h <= 0) {
        return NULL;
    }

    espix_surface_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }

    const size_t bytes = (size_t)w * h * espix_fmt_bpp(fmt);
    s->px = (align == 0) ? buf_alloc(bytes)
                         : heap_caps_aligned_calloc(align, 1, (bytes + align - 1) & ~(align - 1),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s->px == NULL) {
        free(s);
        return NULL;
    }

    s->lock = xSemaphoreCreateMutex();
    if (s->lock == NULL) {
        heap_caps_free(s->px);
        free(s);
        return NULL;
    }

    s->w = w;
    s->h = h;
    s->stride = w;
    s->fmt = fmt;
    s->refs = 1;
    return s;
}

espix_surface_t *espix_surface_new(int w, int h)
{
    return surface_new(w, h, ESPIX_FMT_RGB565, 0);
}

espix_surface_t *espix_surface_new_aligned(int w, int h, size_t align)
{
    return (align >= BUF_ALIGN && (align & (align - 1)) == 0)
         ? surface_new(w, h, ESPIX_FMT_RGB565, align) : NULL;
}

espix_surface_t *espix_surface_new_fmt(int w, int h, espix_fmt_t fmt)
{
    return surface_new(w, h, fmt, 0);
}

espix_surface_t *espix_surface_new_aligned_fmt(int w, int h, espix_fmt_t fmt, size_t align)
{
    return (align >= BUF_ALIGN && (align & (align - 1)) == 0) ? surface_new(w, h, fmt, align) : NULL;
}

espix_surface_t *espix_surface_ref(espix_surface_t *s)
{
    if (s != NULL) {
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    }
    return s;
}

void espix_surface_free(espix_surface_t *s)
{
    if (s == NULL || __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    if (s->lock != NULL) {
        vSemaphoreDelete(s->lock);
    }
    buf_free(s->px);
    free(s);
}

int         espix_surface_width(const espix_surface_t *s)  { return s->w; }
int         espix_surface_height(const espix_surface_t *s) { return s->h; }
espix_px_t *espix_surface_pixels(espix_surface_t *s)       { return s->px; }
uint8_t    *espix_surface_bytes(espix_surface_t *s)        { return (uint8_t *)s->px; }
espix_fmt_t espix_surface_format(const espix_surface_t *s) { return s->fmt; }

void espix_surface_lock(espix_surface_t *s)   { xSemaphoreTake(s->lock, portMAX_DELAY); }
void espix_surface_unlock(espix_surface_t *s) { xSemaphoreGive(s->lock); }

void espix_surface_fill(espix_surface_t *s, espix_rect_t r, espix_px_t px)
{
    op_fill(s->px, s->w, s->h, s->stride, r, px);
}

void espix_surface_blit(espix_surface_t *s, int dst_x, int dst_y,
                        const espix_px_t *src, int src_w, int src_h,
                        int src_stride)
{
    op_blit(s->px, s->w, s->h, s->stride, dst_x, dst_y, src, 0, 0, src_w,
            src_h, src_stride, src_h);
}

/*
 * The software scale: nearest neighbour, and deliberately so.
 *
 * A bilinear filter over a whole photograph is not something this board should
 * be doing in software, and the hardware path filters properly where there is
 * hardware. On the S3 -- which has no PPA at all, so this *is* its
 * implementation -- nearest neighbour at speed beats bilinear at a crawl, and
 * the difference is visible mostly on edges that a downscale was going to
 * soften anyway.
 */
static void sw_scale_565(espix_px_t *dst, int dw, int dh,
                         const espix_px_t *src, int sw, int sh)
{
    for (int y = 0; y < dh; y++) {
        const espix_px_t *srow = src + (size_t)((int64_t)y * sh / dh) * sw;
        espix_px_t       *drow = dst + (size_t)y * dw;

        for (int x = 0; x < dw; x++) {
            drow[x] = srow[(int)((int64_t)x * sw / dw)];
        }
    }
}

/* An XRGB8888 source: the PPA does this in hardware where there is one; this is its fallback. */
static void sw_scale_888(espix_px_t *dst, int dw, int dh,
                         const uint8_t *src, int sw, int sh)
{
    for (int y = 0; y < dh; y++) {
        const uint8_t *srow = src + (size_t)((int64_t)y * sh / dh) * sw * 4;
        espix_px_t    *drow = dst + (size_t)y * dw;

        for (int x = 0; x < dw; x++) {
            const uint8_t *p = srow + (size_t)((int64_t)x * sw / dw) * 4;
            drow[x] = (espix_px_t)(((p[2] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[0] >> 3));
        }
    }
}

static void sw_scale_fmt(espix_px_t *dst, int dw, int dh,
                         const uint8_t *src, int sw, int sh, espix_fmt_t fmt)
{
    if (fmt == ESPIX_FMT_XRGB8888) {
        sw_scale_888(dst, dw, dh, src, sw, sh);
    } else {
        sw_scale_565(dst, dw, dh, (const espix_px_t *)src, sw, sh);
    }
}

esp_err_t espix_surface_scale(espix_surface_t *dst, const espix_surface_t *src)
{
    if (dst == NULL || src == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (dst->w <= 0 || dst->h <= 0 || src->w <= 0 || src->h <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

#if SOC_PPA_SUPPORTED
    if (ppa_scale_rect(dst->px, dst->w, dst->h, src->px, src->w, src->h, src->fmt)) {
        return ESP_OK;
    }
#endif
    sw_scale_fmt(dst->px, dst->w, dst->h, (const uint8_t *)src->px, src->w, src->h, src->fmt);
    return ESP_OK;
}

void espix_surface_outline(espix_surface_t *s, espix_rect_t r, espix_px_t px)
{
    px_outline(s->px, s->w, s->h, s->stride, r, px);
}

void espix_surface_text(espix_surface_t *s, int x, int y, const char *str,
                        espix_px_t fg, espix_px_t bg)
{
    px_text(s->px, s->w, s->h, s->stride, x, y, str, fg, bg);
}

/* ------------------------------------------------------------------ */
/* Benchmark                                                           */
/* ------------------------------------------------------------------ */

/*
 * One operation, repeated, into a surface of its own.
 *
 * A surface rather than the canvas, so the number is about the operation and
 * not about whatever happens to be on the screen -- and so a full-size case does
 * not have to be the canvas's size.
 */
enum { BENCH_FILL, BENCH_BLIT, BENCH_REPAINT, BENCH_WINDOW };

/*
 * A window's content as font8x8 draws it: the frame, the title, the outline,
 * and a grid of text.
 *
 * Only the fills have an accelerated path. The glyphs are drawn pixel by pixel
 * by the CPU and nothing here touches them, so this row is where the two columns
 * are expected to converge -- and the gap between them says how much of a window
 * repaint is text.
 */
static const char BENCH_LINE[] =
    "the quick brown fox jumps over the lazy dog 0123456789";

#define BENCH_TERM_ROWS 20
#define BENCH_WIN_TITLE 18
#define BENCH_WIN_PAD   4
#define BENCH_FG        0xC8D8
#define BENCH_BG        0x18C4
#define BENCH_TITLE_BG  0x3A42
#define BENCH_EDGE      0x4A54

static void bench_window(espix_surface_t *dst, int w, int h)
{
    espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, BENCH_BG);
    espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, BENCH_WIN_TITLE },
                       BENCH_TITLE_BG);
    espix_surface_text(dst, BENCH_WIN_PAD, (BENCH_WIN_TITLE - 8) / 2, "terminal",
                       BENCH_FG, BENCH_TITLE_BG);
    espix_surface_outline(dst, (espix_rect_t){ 0, 0, w, h }, BENCH_EDGE);

    for (int r = 0; r < BENCH_TERM_ROWS; r++) {
        espix_surface_text(dst, BENCH_WIN_PAD,
                           BENCH_WIN_TITLE + BENCH_WIN_PAD + r * 8,
                           BENCH_LINE, BENCH_FG, BENCH_BG);
    }
}

/*
 * A full repaint is what the desktop does when a window moves: the background,
 * then every window in z-order. The two blocks are the two windows it actually
 * has -- the terminal and the about box -- so the row is the workload rather
 * than a shape that happens to be convenient.
 */
#define BENCH_WIN1_X 40
#define BENCH_WIN1_Y 40
#define BENCH_WIN1_W 456
#define BENCH_WIN1_H 186
#define BENCH_WIN2_X 300
#define BENCH_WIN2_Y 190
#define BENCH_WIN2_W 220
#define BENCH_WIN2_H 96

/* Pixels an operation touches, which is what makes a rate comparable. */
static uint64_t bench_pixels(int op, int w, int h)
{
    if (op == BENCH_REPAINT) {
        return (uint64_t)w * h + (uint64_t)BENCH_WIN1_W * BENCH_WIN1_H +
               (uint64_t)BENCH_WIN2_W * BENCH_WIN2_H;
    }
    return (uint64_t)w * h;
}

/*
 * The accelerated path, checked against the pixels it was supposed to write.
 *
 * A fast wrong answer is worse than a slow right one, and the failure modes here
 * are quiet: a cache that was not written back, a block offset off by one, a
 * colour mode that is nearly right. So every accelerated row is verified once
 * before it is timed, on the same buffers, and the answer is reported rather
 * than assumed.
 */
#if SOC_PPA_SUPPORTED
static bool bench_verify(int w, int h)
{
    espix_surface_t *dst = espix_surface_new(w, h);
    espix_surface_t *src = espix_surface_new(w, h);
    bool ok = false;

    if (dst == NULL || src == NULL) {
        espix_surface_free(dst);
        espix_surface_free(src);
        return false;
    }

    espix_px_t *d = espix_surface_pixels(dst);
    espix_px_t *s = espix_surface_pixels(src);

    /* Fill through the accelerator, then look at every pixel. */
    s_sw_only = false;
    espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, 0xABCD);

    ok = true;
    for (int i = 0; i < w * h && ok; i++) {
        if (d[i] != 0xABCD) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "bench: PPA fill wrote %04x at %d, wanted abcd",
                       (unsigned)d[i], i);
            ok = false;
        }
    }

    /* A source written by the software path, copied by the accelerator. */
    if (ok) {
        s_sw_only = true;
        espix_surface_fill(src, (espix_rect_t){ 0, 0, w, h }, 0x1234);
        espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, 0x0000);
        s_sw_only = false;

        espix_surface_blit(dst, 0, 0, s, w, h, w);
        for (int i = 0; i < w * h && ok; i++) {
            if (d[i] != 0x1234) {
                espix_klog(ESPIX_KLOG_WARN, TAG,
                           "bench: PPA blit wrote %04x at %d, wanted 1234",
                           (unsigned)d[i], i);
                ok = false;
            }
        }
    }

    /*
     * And the composite a repaint is: a background, then two blocks at offsets.
     * An offset is a different thing from a copy and is where a block offset
     * that is off by one would show, which is why it is checked separately.
     */
    if (ok && w > BENCH_WIN2_X + BENCH_WIN2_W && h > BENCH_WIN2_Y + BENCH_WIN2_H) {
        s_sw_only = true;
        espix_surface_fill(src, (espix_rect_t){ 0, 0, w, h }, 0x1234);
        s_sw_only = false;

        espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, 0x2222);
        espix_surface_blit(dst, BENCH_WIN1_X, BENCH_WIN1_Y, s,
                           BENCH_WIN1_W, BENCH_WIN1_H, w);
        espix_surface_blit(dst, BENCH_WIN2_X, BENCH_WIN2_Y, s,
                           BENCH_WIN2_W, BENCH_WIN2_H, w);

        if (d[0] != 0x2222 ||
            d[(size_t)BENCH_WIN1_Y * w + BENCH_WIN1_X] != 0x1234 ||
            d[(size_t)BENCH_WIN2_Y * w + BENCH_WIN2_X] != 0x1234) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "bench: PPA composite is %04x/%04x/%04x, wanted "
                       "2222/1234/1234",
                       (unsigned)d[0],
                       (unsigned)d[(size_t)BENCH_WIN1_Y * w + BENCH_WIN1_X],
                       (unsigned)d[(size_t)BENCH_WIN2_Y * w + BENCH_WIN2_X]);
            ok = false;
        }
    }

    /*
     * And the shape the compositor actually blits: a *contiguous* window-sized
     * surface into the canvas at an offset, which is the opposite striding from
     * the check above. Both are real -- one is a canvas blit, the other is a
     * surface into a canvas -- and they fail differently, so both are checked.
     */
    espix_surface_t *win = espix_surface_new(BENCH_WIN1_W, BENCH_WIN1_H);
    if (ok && win != NULL &&
        w >= BENCH_WIN1_X + BENCH_WIN1_W && h >= BENCH_WIN1_Y + BENCH_WIN1_H) {
        espix_px_t *wp = espix_surface_pixels(win);

        s_sw_only = true;
        espix_surface_fill(win, (espix_rect_t){ 0, 0, BENCH_WIN1_W, BENCH_WIN1_H },
                           0x4321);
        s_sw_only = false;

        espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, 0x2222);
        espix_surface_blit(dst, BENCH_WIN1_X, BENCH_WIN1_Y, wp,
                           BENCH_WIN1_W, BENCH_WIN1_H, BENCH_WIN1_W);

        if (d[0] != 0x2222 ||
            d[(size_t)BENCH_WIN1_Y * w + BENCH_WIN1_X] != 0x4321 ||
            d[(size_t)(BENCH_WIN1_Y + BENCH_WIN1_H - 1) * w +
              (BENCH_WIN1_X + BENCH_WIN1_W - 1)] != 0x4321) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "bench: contiguous composite is %04x/%04x, wanted 2222/4321",
                       (unsigned)d[0],
                       (unsigned)d[(size_t)BENCH_WIN1_Y * w + BENCH_WIN1_X]);
            ok = false;
        }
    }
    espix_surface_free(win);

    espix_surface_free(dst);
    espix_surface_free(src);
    return ok;
}
#endif

static uint32_t bench_run(int op, int w, int h, uint32_t iters)
{
    espix_surface_t *dst = espix_surface_new(w, h);
    espix_surface_t *src = (op == BENCH_BLIT) ? espix_surface_new(w, h) : NULL;

    /*
     * Two window-sized surfaces for the repaint, because that is the shape a
     * compositor actually blits: a *contiguous* surface into the canvas at an
     * offset. A block copied out of a wider buffer is a different operation with
     * a different cost -- the source is strided -- and the first version of this
     * row measured that instead, which understated the desktop by half.
     */
    espix_surface_t *win1 = (op == BENCH_REPAINT)
                            ? espix_surface_new(BENCH_WIN1_W, BENCH_WIN1_H) : NULL;
    espix_surface_t *win2 = (op == BENCH_REPAINT)
                            ? espix_surface_new(BENCH_WIN2_W, BENCH_WIN2_H) : NULL;

    if (dst == NULL || (op == BENCH_BLIT && src == NULL) ||
        (op == BENCH_REPAINT && (win1 == NULL || win2 == NULL))) {
        espix_surface_free(dst);
        espix_surface_free(src);
        espix_surface_free(win1);
        espix_surface_free(win2);
        return 0;
    }

    espix_px_t *s  = NULL;
    espix_px_t *w1 = NULL;
    espix_px_t *w2 = NULL;

    if (src != NULL) {
        s = espix_surface_pixels(src);
        /* Non-zero, so a path that writes nothing cannot pass by silence. */
        espix_surface_fill(src, (espix_rect_t){ 0, 0, w, h }, 0x1234);
    }
    if (win1 != NULL) {
        w1 = espix_surface_pixels(win1);
        espix_surface_fill(win1, (espix_rect_t){ 0, 0, BENCH_WIN1_W, BENCH_WIN1_H },
                           0x1111);
    }
    if (win2 != NULL) {
        w2 = espix_surface_pixels(win2);
        espix_surface_fill(win2, (espix_rect_t){ 0, 0, BENCH_WIN2_W, BENCH_WIN2_H },
                           0x2222);
    }

    const int64_t t0 = esp_timer_get_time();
    for (uint32_t i = 0; i < iters; i++) {
        switch (op) {
        case BENCH_FILL:
            espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, (espix_px_t)i);
            break;
        case BENCH_BLIT:
            espix_surface_blit(dst, 0, 0, s, w, h, w);
            break;
        case BENCH_WINDOW:
            bench_window(dst, w, h);
            break;
        default:
            espix_surface_fill(dst, (espix_rect_t){ 0, 0, w, h }, 0x3333);
            espix_surface_blit(dst, BENCH_WIN1_X, BENCH_WIN1_Y, w1,
                               BENCH_WIN1_W, BENCH_WIN1_H, BENCH_WIN1_W);
            espix_surface_blit(dst, BENCH_WIN2_X, BENCH_WIN2_Y, w2,
                               BENCH_WIN2_W, BENCH_WIN2_H, BENCH_WIN2_W);
            break;
        }
    }
    const int64_t t1 = esp_timer_get_time();

    espix_surface_free(dst);
    espix_surface_free(src);
    espix_surface_free(win1);
    espix_surface_free(win2);
    return (uint32_t)(t1 - t0);
}

size_t espix_display_bench(espix_display_bench_t *out, size_t max)
{
    /*
     * Two sizes below the accelerator's break-even and three above it, because
     * the interesting number is where they cross and a curve drawn only above it
     * cannot say. 32x32 is 1024 pixels, which is a glyph-sized fill; 800x600 is
     * a frame.
     */
    /*
     * Two sizes below the accelerator's break-even, three above it, and the
     * desktop's own repaint at the canvas size. The interesting number is where
     * the two curves cross, and a curve drawn only above it cannot say.
     */
    static const struct { const char *op; int kind; int w, h; } cases[] = {
        { "fill",    BENCH_FILL,     32,   32 },
        { "blit",    BENCH_BLIT,     32,   32 },
        { "fill",    BENCH_FILL,     64,   64 },
        { "blit",    BENCH_BLIT,     64,   64 },
        { "fill",    BENCH_FILL,    128,  128 },
        { "blit",    BENCH_BLIT,    128,  128 },
        { "fill",    BENCH_FILL,    256,  256 },
        { "blit",    BENCH_BLIT,    256,  256 },
        { "fill",    BENCH_FILL,    800,  600 },
        { "blit",    BENCH_BLIT,    800,  600 },
        { "repaint", BENCH_REPAINT, 800,  600 },
        { "window",  BENCH_WINDOW,  456,  186 },
    };
    size_t n = 0;

    if (out == NULL) {
        return 0;
    }

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const int w = cases[c].w, h = cases[c].h;
        const uint64_t px = bench_pixels(cases[c].kind, w, h);

        /*
         * A million pixels of work per row: measurable at every size, and about
         * one and a half frames at 800x600 rather than a second of the command.
         */
        uint32_t iters = 1000000u / (uint32_t)px;
        if (iters < 1)   { iters = 1; }
        if (iters > 500) { iters = 500; }

        if (n >= max) {
            return n;
        }
        espix_display_bench_t *row = &out[n++];

        row->op          = cases[c].op;
        row->w           = w;
        row->h           = h;
        row->iters       = iters;
        row->px_per_iter = px;
        row->hw          = NULL;
        row->us_hw       = 0;

        s_sw_only  = true;
        row->us_sw = bench_run(cases[c].kind, w, h, iters);
        s_sw_only  = false;

#if SOC_PPA_SUPPORTED
        /*
         * Forced, because the point of the benchmark is to measure a path the
         * production policy would decline to use at this size. Without it the
         * small rows would report the software number twice and the crossover
         * would stay invisible.
         */
        s_force_hw = true;
        row->hw_ok = bench_verify(w, h);
        row->us_hw = bench_run(cases[c].kind, w, h, iters);
        row->hw    = (cases[c].kind == BENCH_BLIT)   ? "PPA SRM"
                   : (cases[c].kind == BENCH_REPAINT) ? "PPA SRM"
                   : "PPA FILL";
        s_force_hw = false;
#endif
    }

#if SOC_PPA_SUPPORTED
    /*
     * The encode's per-pixel cost: RGB565 -> ARGB8888, which is what an RFB
     * update pays when the client asks for 32bpp. It is neither a fill nor a
     * blit, so the surface rows above cannot show it, and it is the operation
     * the encoder does once per emitted pixel today.
     */
    static const struct { int w, h; } cvt[] = {
        { 32, 32 }, { 128, 128 }, { 456, 186 }, { 800, 600 },
    };

    for (size_t c = 0; c < sizeof(cvt) / sizeof(cvt[0]) && n < max; c++) {
        const int w = cvt[c].w, h = cvt[c].h;

        espix_px_t *src = buf_alloc(buf_size(w, h));
        uint32_t   *dst = buf_alloc((size_t)w * h * 4);
        /* Nor a size the PPA does not take, its output not being whole cache lines. */
        if (src == NULL || dst == NULL || (((size_t)w * h * 4) & (BUF_ALIGN - 1)) != 0) {
            heap_caps_free(src);
            heap_caps_free(dst);
            continue;
        }

        /* Varied and non-zero, so a path that writes nothing cannot pass. */
        for (size_t p = 0; p < (size_t)w * h; p++) {
            src[p] = (espix_px_t)(p * 2654435761u);
        }

        const uint64_t px = (uint64_t)w * h;
        uint32_t iters = 1000000u / (uint32_t)px;
        if (iters < 1)   { iters = 1; }
        if (iters > 500) { iters = 500; }

        espix_display_bench_t *row = &out[n++];
        row->op          = "convert";
        row->w           = w;
        row->h           = h;
        row->iters       = iters;
        row->px_per_iter = px;
        row->hw          = NULL;
        row->us_hw       = 0;

        s_sw_only  = true;
        row->us_sw = bench_convert_run(src, dst, w, h, iters, false);
        s_sw_only  = false;

        s_force_hw = true;
        row->hw_ok = bench_convert_verify(src, dst, w, h);
        row->us_hw = bench_convert_run(src, dst, w, h, iters, true);
        row->hw    = "PPA SRM";
        s_force_hw = false;

        heap_caps_free(src);
        heap_caps_free(dst);
    }
#endif

    return n;
}

/* ------------------------------------------------------------------ */
/* The service                                                         */
/* ------------------------------------------------------------------ */

static espix_canvas_t *s_canvas;
static bool            s_up;

/* The one owner of the screen, or NULL when nothing does. */
static const espix_screen_t *s_owner;

/* Who had the screen before the current owner, so giving it up puts the last one back; a release takes a screen out. */
#define ESPIX_SCREEN_PREV_MAX 4
static const espix_screen_t *s_prev[ESPIX_SCREEN_PREV_MAX];
static int                   s_prev_n;

/* The size to put back when the owner that changed it lets go. */
static int  s_mode_restore_w;
static int  s_mode_restore_h;
static bool s_mode_restore_valid;

/* Defined at the service end of this file; the owner's mode needs it here. */
static esp_err_t display_set_size(int w, int h, bool persist);

/* Put back the size an app borrowed; still pending when there is no memory for it yet. */
static void mode_restore(void)
{
    if (!s_mode_restore_valid) {
        return;
    }
    if (display_set_size(s_mode_restore_w, s_mode_restore_h, false) == ESP_OK) {
        s_mode_restore_valid = false;
        return;
    }
    espix_klog(ESPIX_KLOG_WARN, TAG, "no memory to go back to %dx%d yet; kept for later",
               s_mode_restore_w, s_mode_restore_h);
}

/*
 * A screen that wants the canvas to itself declares the size it wants. Applied
 * when it takes the canvas and put back when it gives it up, and deliberately
 * not written to /etc/display.conf -- this is the running app's mode, not the
 * user's desktop setting.
 */
static void display_owner_mode(const espix_screen_t *screen)
{
    if (s_canvas == NULL) {
        return;
    }

    const int cw = espix_canvas_width(s_canvas);
    const int ch = espix_canvas_height(s_canvas);

    if (screen->full_w <= 0 || screen->full_h <= 0) {
        /*
         * No mode of its own: give back the size an app borrowed. This is here
         * as well as in release() because an app that exits without closing its
         * gfx handle never releases anything -- and the next owner claiming is
         * what has to put the canvas right. Doom exits that way, deliberately.
         */
        if (s_mode_restore_valid) {
            espix_klog(ESPIX_KLOG_INFO, TAG,
                       "%s takes the canvas back at %dx%d", screen->name,
                       s_mode_restore_w, s_mode_restore_h);
            mode_restore();
        }
        return;
    }

    if (screen->full_w == cw && screen->full_h == ch) {
        return;
    }
    if (!espix_display_size_ok(screen->full_w, screen->full_h)) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "%s wants %dx%d, which this display will not take; staying "
                   "at %dx%d", screen->name, screen->full_w, screen->full_h,
                   cw, ch);
        return;
    }

    /*
     * The size to go back to is the one before the *first* app mode in this
     * stretch, so an app handing over to another app does not make the second
     * one's exit restore the first one's mode.
     */
    if (!s_mode_restore_valid) {
        s_mode_restore_w     = cw;
        s_mode_restore_h     = ch;
        s_mode_restore_valid = true;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "%s takes the canvas at %dx%d (was %dx%d)",
               screen->name, screen->full_w, screen->full_h, cw, ch);
    (void)display_set_size(screen->full_w, screen->full_h, false);
}

/* Pointer position; see espix_display_pointer(). */
static int s_ptr_x, s_ptr_y;

/* What a viewer gets when nothing owns the screen. */
static espix_display_default_t s_default;
static bool                    s_default_up;

/*
 * Whether a viewer is attached at all -- which is a different question from
 * whether the viewer started the default content, and conflating the two is
 * what lost the console: start a desktop from the serial console, attach a
 * viewer to it, and `desktop stop` fell back to a plain canvas rather than a
 * shell, because this viewer had never started a console.
 */
static bool                    s_viewer;

/* RFB delivers X11 keysyms; the ASCII range is its own keysym. Exported so
 * every input source and the console agree on what a key means. */
char espix_keysym_char(uint32_t ks)
{
    if (ks >= 0x20 && ks <= 0x7E) {
        return (char)ks;
    }
    switch (ks) {
    case 0xFF0D:                    /* Return */
    case 0xFF8D: return '\r';     /* KP_Enter */
    case 0xFF08: return '\b';     /* BackSpace */
    default:     return 0;
    }
}

/*
 * How many input events a second are arriving, which with the update counter at
 * the other end is what says whether a drag is queueing. See the note on the
 * queue counters in rfb.c: a smooth-then-chugging drag is a backlog, and a
 * backlog is invisible in a cost per motion.
 */
static struct {
    uint32_t n;
    int64_t  since;
} s_in_q;

void espix_display_input(const espix_input_event_t *ev)
{
    if (ev == NULL || !s_up) {
        return;
    }

    const int64_t now = esp_timer_get_time();

    s_in_q.n++;
    if (s_in_q.since == 0) {
        s_in_q.since = now;
    }
    if (now - s_in_q.since >= 1000000) {
        /*
         * DEBUG, and deliberately not a conditional INFO like the encoder's
         * queue line: there is no value here that means "something is wrong".
         * Any non-zero count is normal, so the only thing this can report is
         * volume -- a question for a profiler, not for the ring.
         */
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "queue: %u input events in the last "
                   "second", (unsigned)s_in_q.n);
        s_in_q.n     = 0;
        s_in_q.since = now;
    }

    if (ev->kind == ESPIX_INPUT_POINTER) {
        s_ptr_x = ev->x;
        s_ptr_y = ev->y;
    } else if (ev->kind == ESPIX_INPUT_MOTION) {
        s_ptr_x += ev->x;
        s_ptr_y += ev->y;
    }

    /*
     * Clamped here, because this is where the position is owned -- and because
     * a delta pushed against an edge accumulates without ever leaving it. A
     * local mouse held at the right-hand border adds to s_ptr_x for as long as
     * it is pushed; the cursor stops at the border, which is the owner's
     * clamping, and the number underneath does not.
     *
     * That number is handed out again by espix_display_pointer(), and
     * espix_input_event_t.x is 16 bits -- so a pointer event built from a
     * position that has run past 32767 wraps, and the cursor lands somewhere
     * unrelated the next time a button is pressed. Which is exactly what it
     * looked like: push the pointer into an edge, click, and it jumps.
     */
    /*
     * The canvas's size, not the build-time default. A display set to 1024x768
     * has 224 more columns than this used to allow, and they were unreachable:
     * every move re-clamped the pointer to the size the firmware was built at.
     */
    const int cw = s_canvas != NULL ? espix_canvas_width(s_canvas) : ESPIX_DISPLAY_W;
    const int ch = s_canvas != NULL ? espix_canvas_height(s_canvas) : ESPIX_DISPLAY_H;

    if (s_ptr_x < 0)      { s_ptr_x = 0; }
    if (s_ptr_y < 0)      { s_ptr_y = 0; }
    if (s_ptr_x > cw - 1) { s_ptr_x = cw - 1; }
    if (s_ptr_y > ch - 1) { s_ptr_y = ch - 1; }

    /*
     * Dispatched in the poster's context rather than through a queue of this
     * service's own. The owner is the only consumer, so a queue would buy a
     * task and a copy for nothing -- and it would make the round trip
     * asynchronous, which is exactly what the old desktop task needed a
     * priority above the RFB task to paper over.
     *
     * With no owner the event is dropped rather than given to anything. The
     * desktop used to be this service's own fallback consumer and is a client
     * now, so there is nobody here to hand it to -- and the position above has
     * already moved, which is the part the service owns.
     */
    if (s_owner != NULL) {
        s_owner->input(s_owner->ctx, ev);
    }
}

void espix_display_pointer(int *x, int *y)
{
    if (x != NULL) {
        *x = s_ptr_x;
    }
    if (y != NULL) {
        *y = s_ptr_y;
    }
}

esp_err_t espix_display_claim(const espix_screen_t *screen)
{
    if (!s_up || screen == NULL || screen->input == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /*
     * Takeover, not refusal. A new owner is what `startx` does to a console:
     * the old one is not destroyed and not consulted -- it keeps its own state
     * and simply stops being the thing that is rendered. Refusing instead made
     * "run the desktop from the console" impossible, which is the one place
     * you would most want to do it from.
     */
    if (s_owner != NULL && s_owner != screen) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: %s -> %s",
                   s_owner->name, screen->name);
    } else {
        espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: %s", screen->name);
    }

    /* The pointer is its owner's: a new one shows its own, or none. */
    if (s_owner != screen && s_canvas != NULL) {
        espix_canvas_lock(s_canvas);
        espix_canvas_cursor_at(s_canvas, 0, 0, false);
        espix_canvas_unlock(s_canvas);
    }
    /* Whoever had it goes back when this one gives it up; past the depth the oldest is dropped. */
    if (s_owner != NULL && s_owner != screen) {
        if (s_prev_n < ESPIX_SCREEN_PREV_MAX) {
            s_prev[s_prev_n++] = s_owner;
        } else {
            memmove(&s_prev[0], &s_prev[1],
                    sizeof(s_prev[0]) * (ESPIX_SCREEN_PREV_MAX - 1));
            s_prev[ESPIX_SCREEN_PREV_MAX - 1] = s_owner;
        }
    }
    s_owner = screen;
    display_owner_mode(screen);
    if (screen->repaint != NULL) {
        screen->repaint(screen->ctx);
    }
    return ESP_OK;
}

/*
 * While an app is starting, the console is deliberately NOT brought back. The
 * app has just freed the desktop to make room for itself, and re-creating the
 * console's canvas in that window would spend the memory the app is waiting
 * for -- as well as putting a console on screen for the second it takes to
 * load. The canvas is cleared instead, so the viewer sees a blank screen until
 * the app draws its first frame.
 */
static bool s_hold_default;

void espix_display_hold(bool on)
{
    s_hold_default = on;
}

/* screen taken out of the restore stack: one that gives up the screen while displaced is never put back. */
static void prev_drop(const espix_screen_t *screen)
{
    int n = 0;
    for (int i = 0; i < s_prev_n; i++) {
        if (s_prev[i] != screen) {
            s_prev[n++] = s_prev[i];
        }
    }
    for (int i = n; i < s_prev_n; i++) {
        s_prev[i] = NULL;
    }
    s_prev_n = n;
}

void espix_display_release(const espix_screen_t *screen)
{
    if (s_owner != screen) {
        prev_drop(screen);
        return;
    }

    s_owner = NULL;
    if (s_canvas != NULL) {
        espix_canvas_lock(s_canvas);
        espix_canvas_cursor_at(s_canvas, 0, 0, false);
        espix_canvas_unlock(s_canvas);
    }

    /*
     * And the canvas goes back to the size the app borrowed it at -- before
     * anything else draws, whoever that turns out to be. An app that closes
     * still holds its memory, so this can fail; espix_display_settle() retries
     * once the app has gone.
     */
    mode_restore();

    /* The screen that had it before comes back: the desktop an app was run from, or the console. */
    prev_drop(screen);
    if (s_prev_n > 0) {
        const espix_screen_t *const prev = s_prev[--s_prev_n];

        s_prev[s_prev_n] = NULL;
        s_owner = prev;
        display_owner_mode(prev);
        if (prev->repaint != NULL) {
            prev->repaint(prev->ctx);
        }
        return;
    }

    if (s_hold_default && s_canvas != NULL) {
        /*
         * The canvas's own size, not the build-time default: an app that took
         * it at 320x240 gives it back at the desktop's size, and clearing the
         * built-in one would leave the game's pixels down the right-hand side.
         */
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, 0x0000);
        espix_canvas_unlock(s_canvas);
        return;
    }

    /*
     * Whatever a viewer should see when nothing owns the screen. The console
     * re-claims itself if it is still running -- which is what makes
     * "desktop stop" bring it back -- and the built-in content is the floor
     * when there is no console either.
     */
    if (s_default.start != NULL && (s_default_up || s_viewer)) {
        if (s_default.start() == ESP_OK) {
            s_default_up = true;
            return;
        }
    }

    /*
     * Nothing to fall back to, so the floor is a plain background rather than
     * content. The desktop is a client now, like the console, so the service
     * has nothing of its own to draw.
     */
    espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: none");
    if (s_canvas != NULL) {
        /* The canvas's own size: the floor has to cover whatever it is now. */
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, COL_BG);
        espix_canvas_unlock(s_canvas);
    }
}

void espix_display_settle(void)
{
    if (!s_mode_restore_valid || (s_owner != NULL && s_owner->full_w > 0)) {
        return;
    }
    mode_restore();
    if (!s_mode_restore_valid && s_owner == NULL && s_canvas != NULL) {
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, COL_BG);
        espix_canvas_unlock(s_canvas);
    }
}

const char *espix_display_owner(void)
{
    return s_owner != NULL ? s_owner->name : "";
}

bool espix_display_lossless(void)
{
    return s_owner != NULL && s_owner->lossless;
}

bool espix_display_owns(const espix_screen_t *screen)
{
    return screen != NULL && s_owner == screen;
}

void espix_display_set_default(const espix_display_default_t *def)
{
    if (def != NULL) {
        s_default = *def;
    } else {
        memset(&s_default, 0, sizeof(s_default));
    }
}

void espix_display_viewer_attached(void)
{
    /*
     * Only when nothing else owns the screen. A desktop that is already
     * running is what the viewer should see -- starting a console over it
     * would be the server second-guessing the user.
     */
    s_viewer = true;

    if (s_owner == NULL && s_default.start != NULL) {
        if (s_default.start() == ESP_OK) {
            s_default_up = true;
        }
    }
}

bool espix_display_frame_taken(uint32_t seq)
{
    const espix_canvas_t *c = espix_display_canvas();

    return !s_viewer || c == NULL || (int32_t)(c->taken - seq) >= 0;
}

void espix_display_viewer_detached(void)
{
    s_viewer = false;
    espix_display_taken();      /* with nobody to send to, whatever waited is taken */

    if (s_default_up && s_default.stop != NULL) {
        s_default.stop();
        s_default_up = false;
    }
}

/* ------------------------------------------------------------------ */
/* Service                                                             */
/* ------------------------------------------------------------------ */

espix_canvas_t *espix_display_canvas(void) { return s_canvas; }
bool            espix_display_ready(void)  { return s_up; }

/*
 * The one place the canvas changes size. Persisting is the whole difference
 * between the user choosing a desktop resolution, which is remembered, and an
 * app's own mode being applied and put back, which is not -- /etc/display.conf
 * is the user's to write and not an app's.
 */
static esp_err_t display_set_size(int w, int h, bool persist)
{
    if (!s_up || s_canvas == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (w == espix_canvas_width(s_canvas) && h == espix_canvas_height(s_canvas)) {
        return ESP_OK;
    }

    const esp_err_t err = espix_canvas_resize(s_canvas, w, h);
    if (err != ESP_OK) {
        return err;
    }

    /* The pointer is the service's, not an owner's; keep it on the new screen. */
    if (s_ptr_x > w - 1) { s_ptr_x = w - 1; }
    if (s_ptr_y > h - 1) { s_ptr_y = h - 1; }

    if (persist) {
        /* Remembered, so a reboot comes back at the size that was chosen. */
        display_conf_write(w, h);
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "display resized to %dx%d", w, h);

    /*
     * The owner re-lays out from its own model. Called with the canvas
     * unlocked: the callback draws, and it must take the lock itself like any
     * other draw.
     */
    if (s_owner != NULL && s_owner->resized != NULL) {
        s_owner->resized(s_owner->ctx);
    }
    return ESP_OK;
}

esp_err_t espix_display_resize(int w, int h)
{
    return display_set_size(w, h, true);
}

static esp_err_t display_up(void)
{
    if (s_up) {
        return ESP_OK;
    }

    /* Whatever /etc/display.conf last saved, or the built-in default. */
    int w = ESPIX_DISPLAY_W, h = ESPIX_DISPLAY_H;
    (void)display_conf_read(&w, &h);

    s_canvas = espix_canvas_new(w, h, "espix");
    if (s_canvas == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot allocate a %dx%d canvas", w, h);
        return ESP_ERR_NO_MEM;
    }

    /*
     * No task and no queue of this service's own. Input is dispatched in the
     * poster's context and the owner draws, so a task would buy nothing but a
     * copy per event and a priority puzzle -- which is exactly what the old
     * desktop task needed one to paper over.
     */
    s_ptr_x = w / 3;
    s_ptr_y = h / 3;

    s_up = true;

    /*
     * The whole screen is damage once, so a client that asks for an
     * incremental update before it has ever seen a frame still gets one. Well
     * behaved clients ask for a full update first and this is simply dropped.
     */
    espix_canvas_lock(s_canvas);
    espix_canvas_damage(s_canvas, (espix_rect_t){ 0, 0, w, h });
    espix_canvas_unlock(s_canvas);

    /*
     * Cleared rather than painted: what goes on the screen is an owner's
     * business and there is none yet. A viewer that attaches gets the console;
     * one that attaches while something already owns the screen gets that.
     */
    espix_canvas_lock(s_canvas);
    espix_canvas_fill(s_canvas, (espix_rect_t){ 0, 0, w, h }, COL_BG);
    espix_canvas_unlock(s_canvas);

    espix_klog(ESPIX_KLOG_INFO, TAG, "display %dx%d up", w, h);
    return ESP_OK;
}

static void display_down(void)
{
    if (!s_up) {
        return;
    }

    /*
     * An owner that outlived its canvas would be holding a pointer to freed
     * memory, and its own teardown is what releases it -- so say so rather than
     * guessing at a teardown from here.
     */
    if (s_owner != NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "display stopped while %s still owned the screen",
                   s_owner->name);
        s_owner = NULL;
    }
    s_prev_n = 0;

    if (s_canvas != NULL) {
        espix_canvas_free(s_canvas);
        s_canvas = NULL;
    }

    s_up = false;
}

esp_err_t espix_display_start(void) { return display_up(); }
void      espix_display_stop(void)  { display_down(); }

/* Defined in rfb.c: the RFB listener is a backend of this service. */
esp_err_t espix_display_rfb_listen(uint16_t port);
void      espix_display_rfb_stop(void);

/* The viewer only: the desktop on the canvas may be what asked for the shutdown. */
static void vnc_shutdown(int64_t deadline_us)
{
    (void)deadline_us;
    espix_display_vnc_stop();
}

esp_err_t espix_display_vnc_start(uint16_t port)
{
    if (port == 0) {
        port = 5900;
    }

    /* Already serving: a second start is only an error if it disagrees about
     * the port, and in neither case may it disturb the desktop underneath. */
    if (espix_display_vnc_running()) {
        return espix_display_vnc_port() == port ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    /*
     * The backend needs a canvas; the canvas does not need the backend. Brought
     * up here for convenience -- "vnc start" on a cold board should just work
     * -- but only taken back down on the failure path if this call is what
     * brought it up.
     */
    const bool      was_up = s_up;
    const esp_err_t err    = display_up();
    if (err != ESP_OK) {
        return err;
    }

    const esp_err_t lerr = espix_display_rfb_listen(port);
    if (lerr != ESP_OK) {
        if (!was_up) {
            display_down();
        }
        return lerr;
    }
    (void)espix_shutdown_add(ESPIX_SHUTDOWN_HARDWARE, vnc_shutdown, "display");
    return ESP_OK;
}

void espix_display_vnc_stop(void)
{
    /*
     * The backend only: the canvas outlives it, which is the whole point of the
     * split. "display stop" is what frees the memory, and the command says so
     * rather than leaving someone to wonder where two megabytes went.
     */
    espix_display_rfb_stop();
}
