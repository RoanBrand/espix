/*
 * The canvas: the screen's pixels, what changed in them and what moved, for whoever sends them on (rfb.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "espix_kernel.h"
#include "espix_pixels.h"
#include "font_console.h"

#define TAG "display"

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
    bool             copies;          /* and takes a move as a copy */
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

static espix_rect_t rect_clip(const espix_canvas_t *c, espix_rect_t r)
{
    return espix_rect_clip(r, c->w, c->h);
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

espix_canvas_t *espix_canvas_new(int w, int h, const char *name)
{
    if (w <= 0 || h <= 0) {
        return NULL;
    }

    espix_canvas_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }

    c->px = espix_px_alloc((size_t)w * h * sizeof(espix_px_t));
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
    heap_caps_free(c->px);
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

    espix_px_t *px = espix_px_alloc((size_t)w * h * sizeof(espix_px_t));
    if (px == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* A viewer is sent all of it, perhaps before anything is drawn. */
    memset(px, 0, (size_t)w * h * sizeof(espix_px_t));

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
        old = __atomic_exchange_n(&c->retired, old, __ATOMIC_ACQ_REL);
    }
    espix_canvas_unlock(c);

    heap_caps_free(old);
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

bool espix_canvas_taken(const espix_canvas_t *c, uint32_t seq) { return (int32_t)(c->taken - seq) >= 0; }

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

/* Without the lock, which an app may hold for a whole frame: whoever has it only asks if the pixels might still be read. */
void espix_canvas_read_end(espix_canvas_t *c)
{
    c->nread = 0;
    __atomic_store_n(&c->reading, false, __ATOMIC_RELEASE);
    heap_caps_free(__atomic_exchange_n(&c->retired, NULL, __ATOMIC_ACQ_REL));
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

    r = espix_rect_clip(r, c->w, c->h);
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

bool espix_canvas_drag_is_remote(const espix_canvas_t *c) { return c->cursor_remote && c->copies; }

void     espix_canvas_mark_full(espix_canvas_t *c)          { c->full_reads++; }
uint32_t espix_canvas_full_reads(const espix_canvas_t *c)   { return c->full_reads; }

void espix_canvas_cursor_remote(espix_canvas_t *c, bool on, bool copies)
{
    c->copies = copies;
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

bool espix_canvas_copy_rect(const espix_canvas_t *c, espix_rect_t r,
                            espix_px_t *dst, int dw, int dh, int dstride,
                            int dx, int dy)
{
    if (c == NULL || c->px == NULL || dst == NULL || r.w <= 0 || r.h <= 0) {
        return false;
    }

    const espix_pic_t  from = espix_pic_565(c->px, c->w, c->h, c->w), to = espix_pic_565(dst, dw, dh, dstride);
    const espix_draw_t job  = { .op = ESPIX_DRAW_COPY, .alpha = 255, .src = &from, .to = { dx, dy, r.w, r.h }, .from = r };
    return espix_draw(&to, &job, 1);
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

void espix_canvas_fill(espix_canvas_t *c, espix_rect_t r, espix_px_t px)
{
    r = rect_clip(c, r);
    espix_px_fill(c->px, c->w, c->h, c->w, r, px);
    espix_canvas_damage(c, r);
}

void espix_canvas_blit(espix_canvas_t *c, int dst_x, int dst_y,
                       const espix_px_t *src, int src_w, int src_h, int src_stride)
{
    espix_px_blit(c->px, c->w, c->h, c->w, dst_x, dst_y, src, 0, 0, src_w, src_h,
            src_stride, src_h);
    espix_canvas_damage(c, (espix_rect_t){ dst_x, dst_y, src_w, src_h });
}

void espix_canvas_outline(espix_canvas_t *c, espix_rect_t r, espix_px_t px)
{
    espix_px_outline(c->px, c->w, c->h, c->w, r, px);
    espix_canvas_damage(c, r);
}

void espix_canvas_text(espix_canvas_t *c, int x, int y, const char *s,
                       espix_px_t fg, espix_px_t bg)
{
    const int x0 = x;

    espix_px_text(c->px, c->w, c->h, c->w, x, y, s, fg, bg);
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
    r = espix_rect_clip(r, s->w, s->h);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }

    /*
     * The offset goes in as an offset, not into the pointer. PPA takes the input
     * buffer's alignment on trust, so a pointer moved by an odd number of pixels
     * is read unaligned and comes back as garbage -- which looked like a window
     * being eaten by the one dragged over it.
     */
    espix_px_blit(c->px, c->w, c->h, c->w, x + r.x, y + r.y,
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

void espix_canvas_scale_surface(espix_canvas_t *c, const espix_surface_t *s)
{
    if (c == NULL || s == NULL || s->w <= 0 || s->h <= 0) {
        return;
    }

    const espix_pic_t to = espix_pic_565(c->px, c->w, c->h, c->w);
    espix_px_scale(&to, s);
    espix_canvas_damage(c, (espix_rect_t){ 0, 0, c->w, c->h });
}
