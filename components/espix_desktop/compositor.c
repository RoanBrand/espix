/*
 * The compositor: layers -- a surface at a place, in a band -- put on the canvas in order.
 *
 * Every layer keeps its pixels, so a move or a raise is a blit and never a redraw, and a
 * viewer is told to copy what it already has (RFB CopyRect) instead of being sent it again.
 * What draws into a layer (LVGL, an overlay) only says which of its pixels changed; the
 * damage collects here and goes onto the canvas once per frame, in one hold of the canvas
 * so no update sees half of it.
 */

#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"

#include "desk.h"

#define LAYER_MAX   24
#define DAMAGE_MAX  16

/* How often a drag lets the screen catch up: motions inside one tick are one motion. */
#define DRAG_TICK_US (16 * 1000)

struct desk_layer {
    desk_band_t      band;
    int              x, y, w, h;
    espix_surface_t *surf;
    bool             sized;         /* w x h its own, not the surface's */
    espix_px_t       rim;           /* what neither the surface nor the overlay covers */
    bool             hidden;
    void            *owner;

    espix_rect_t         ov;        /* layer coordinates; empty: no overlay */
    desk_overlay_fn      ov_fn;
    desk_overlay_jpeg_fn ov_jpeg;
    void                *ov_ctx;
    espix_rect_t         ov_over;
};

/* Bottom first: the array is the stacking order, bands kept in order within it. */
static desk_layer_t *s_layers[LAYER_MAX];
static int           s_n;

static espix_rect_t s_dmg[DAMAGE_MAX];
static int          s_ndmg;

static desk_layer_t *s_drag;
static int64_t       s_drag_at;
static bool          s_drag_owed;       /* a motion the screen has not caught up with, to here */
static int           s_drag_x, s_drag_y;
static bool          s_body_stale;      /* a lazy drag left the dragged window out of the canvas, here */
static espix_rect_t  s_body;
static uint32_t      s_body_full;       /* the canvas's full reads when it went stale */

/* ------------------------------------------------------------------ */
/* Rectangles                                                          */
/* ------------------------------------------------------------------ */

espix_rect_t desk_rect_meet(espix_rect_t a, espix_rect_t b)
{
    const int x0 = a.x > b.x ? a.x : b.x;
    const int y0 = a.y > b.y ? a.y : b.y;
    const int x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    const int y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);

    return (x1 > x0 && y1 > y0) ? (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 }
                                : (espix_rect_t){ 0, 0, 0, 0 };
}

espix_rect_t desk_rect_union(espix_rect_t a, espix_rect_t b)
{
    if (desk_rect_empty(a)) {
        return b;
    }
    if (desk_rect_empty(b)) {
        return a;
    }
    const int x0 = a.x < b.x ? a.x : b.x;
    const int y0 = a.y < b.y ? a.y : b.y;
    const int x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    const int y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);

    return (espix_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

bool desk_rect_empty(espix_rect_t r)
{
    return r.w <= 0 || r.h <= 0;
}

bool desk_rect_overlap(espix_rect_t a, espix_rect_t b)
{
    return !desk_rect_empty(a) && !desk_rect_empty(b)
        && a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool desk_rect_inside(espix_rect_t in, espix_rect_t out)
{
    return in.x >= out.x && in.y >= out.y
        && in.x + in.w <= out.x + out.w && in.y + in.h <= out.y + out.h;
}

bool desk_rect_has(espix_rect_t r, int x, int y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

size_t desk_rect_cut(espix_rect_t r, espix_rect_t hole, espix_rect_t *out)
{
    if (!desk_rect_overlap(r, hole)) {
        out[0] = r;
        return 1;
    }
    size_t n = 0;

    if (hole.y > r.y) {
        out[n++] = (espix_rect_t){ r.x, r.y, r.w, hole.y - r.y };
    }
    if (hole.y + hole.h < r.y + r.h) {
        out[n++] = (espix_rect_t){ r.x, hole.y + hole.h, r.w, r.y + r.h - (hole.y + hole.h) };
    }
    const int y0 = hole.y > r.y ? hole.y : r.y;
    const int y1 = (hole.y + hole.h) < (r.y + r.h) ? (hole.y + hole.h) : (r.y + r.h);

    if (hole.x > r.x) {
        out[n++] = (espix_rect_t){ r.x, y0, hole.x - r.x, y1 - y0 };
    }
    if (hole.x + hole.w < r.x + r.w) {
        out[n++] = (espix_rect_t){ hole.x + hole.w, y0, r.x + r.w - (hole.x + hole.w), y1 - y0 };
    }
    return n;
}

static int64_t rect_area(espix_rect_t r)
{
    return desk_rect_empty(r) ? 0 : (int64_t)r.w * r.h;
}

/* ------------------------------------------------------------------ */
/* Layers                                                              */
/* ------------------------------------------------------------------ */

espix_rect_t comp_layer_rect(const desk_layer_t *l)
{
    if (l == NULL || l->surf == NULL) {
        return (espix_rect_t){ 0, 0, 0, 0 };
    }
    return (espix_rect_t){ l->x, l->y, l->w, l->h };
}

void            *comp_layer_owner(const desk_layer_t *l)    { return l->owner; }
desk_band_t      comp_layer_band(const desk_layer_t *l)     { return l->band; }
espix_surface_t *comp_layer_surface(desk_layer_t *l)        { return l->surf; }
bool             comp_layer_hidden(const desk_layer_t *l)   { return l->hidden; }

static int layer_index(const desk_layer_t *l)
{
    for (int i = 0; i < s_n; i++) {
        if (s_layers[i] == l) {
            return i;
        }
    }
    return -1;
}

/* Where a layer of this band goes to be the top of its band. */
static int band_top_slot(desk_band_t band)
{
    int i = 0;

    while (i < s_n && s_layers[i]->band <= band) {
        i++;
    }
    return i;
}

desk_layer_t *comp_layer_new(desk_band_t band, int x, int y, espix_surface_t *s, void *owner)
{
    if (s == NULL || s_n >= LAYER_MAX) {
        return NULL;
    }
    desk_layer_t *l = calloc(1, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    l->band   = band;
    l->x      = x;
    l->y      = y;
    l->surf   = s;
    l->w      = espix_surface_width(s);
    l->h      = espix_surface_height(s);
    l->owner  = owner;
    l->hidden = true;           /* shown by its owner once it has been drawn */

    desk_lock();
    const int at = band_top_slot(band);
    memmove(&s_layers[at + 1], &s_layers[at], sizeof(s_layers[0]) * (size_t)(s_n - at));
    s_layers[at] = l;
    s_n++;
    desk_unlock();
    return l;
}

void comp_layer_free(desk_layer_t *l)
{
    if (l == NULL) {
        return;
    }
    desk_lock();
    const int i = layer_index(l);
    if (i >= 0) {
        if (!l->hidden) {
            comp_damage(comp_layer_rect(l));
        }
        memmove(&s_layers[i], &s_layers[i + 1], sizeof(s_layers[0]) * (size_t)(s_n - i - 1));
        s_layers[--s_n] = NULL;
    }
    if (s_drag == l) {
        s_drag = NULL;
    }
    input_forget(l);
    desk_unlock();
    free(l);
}

void comp_layer_set_surface(desk_layer_t *l, espix_surface_t *s, int x, int y)
{
    if (l == NULL || s == NULL) {
        return;
    }
    desk_lock();
    const espix_rect_t was = comp_layer_rect(l);
    l->surf = s;
    l->x    = x;
    l->y    = y;
    if (!l->sized) {
        l->w = espix_surface_width(s);
        l->h = espix_surface_height(s);
    }
    if (!l->hidden) {
        comp_damage(was);
        comp_damage(comp_layer_rect(l));
    }
    desk_unlock();
}

void comp_layer_set_extent(desk_layer_t *l, int w, int h)
{
    desk_lock();
    const espix_rect_t was = comp_layer_rect(l);
    l->sized = true;
    l->w     = w;
    l->h     = h;
    if (!l->hidden) {
        comp_damage(was);
        comp_damage(comp_layer_rect(l));
    }
    desk_unlock();
}

void comp_layer_set_rim(desk_layer_t *l, espix_px_t rim)
{
    desk_lock();
    l->rim = rim;
    if (!l->hidden) {
        comp_damage(comp_layer_rect(l));
    }
    desk_unlock();
}

void comp_layer_show(desk_layer_t *l, bool on)
{
    if (l == NULL || l->hidden == !on) {
        return;
    }
    desk_lock();
    l->hidden = !on;
    comp_damage(comp_layer_rect(l));
    desk_unlock();
}

bool comp_layer_raise(desk_layer_t *l)
{
    desk_lock();
    const int i  = layer_index(l);
    const int to = (i >= 0) ? band_top_slot(l->band) - 1 : -1;
    const bool moved = i >= 0 && to > i;

    if (moved) {
        memmove(&s_layers[i], &s_layers[i + 1], sizeof(s_layers[0]) * (size_t)(to - i));
        s_layers[to] = l;
        if (!l->hidden) {
            comp_damage(comp_layer_rect(l));
        }
    }
    desk_unlock();
    return moved;
}

desk_layer_t *comp_layer_top(desk_band_t band)
{
    for (int i = s_n - 1; i >= 0; i--) {
        if (s_layers[i]->band == band && !s_layers[i]->hidden) {
            return s_layers[i];
        }
    }
    return NULL;
}

desk_layer_t *comp_layer_at(int x, int y)
{
    for (int i = s_n - 1; i >= 0; i--) {
        if (!s_layers[i]->hidden && desk_rect_has(comp_layer_rect(s_layers[i]), x, y)) {
            return s_layers[i];
        }
    }
    return NULL;
}

desk_layer_t *comp_layer_near(int x, int y, int margin)
{
    for (int i = s_n - 1; i >= 0; i--) {
        const desk_layer_t *l = s_layers[i];
        const espix_rect_t  r = comp_layer_rect(l);

        if (l->hidden) {
            continue;
        }
        if (desk_rect_has(r, x, y)
            || (l->band == DESK_BAND_WIN
                && desk_rect_has((espix_rect_t){ r.x - margin, r.y - margin, r.w + 2 * margin, r.h + 2 * margin }, x, y))) {
            return s_layers[i];
        }
    }
    return NULL;
}

void comp_layer_set_overlay(desk_layer_t *l, espix_rect_t r, desk_overlay_fn fn,
                            desk_overlay_jpeg_fn jpeg, void *ctx)
{
    desk_lock();
    l->ov      = (fn != NULL) ? r : (espix_rect_t){ 0, 0, 0, 0 };
    l->ov_fn   = fn;
    l->ov_jpeg = jpeg;
    l->ov_ctx  = ctx;
    comp_layer_damage(l, r);
    desk_unlock();
}

void comp_layer_set_overlay_over(desk_layer_t *l, espix_rect_t r)
{
    desk_lock();
    const espix_rect_t was = l->ov_over;

    l->ov_over = desk_rect_empty(r) ? (espix_rect_t){ 0, 0, 0, 0 } : r;
    comp_layer_damage(l, was);
    comp_layer_damage(l, l->ov_over);
    desk_unlock();
}

/* The overlay in canvas coordinates, or empty. */
static espix_rect_t layer_ov(const desk_layer_t *l)
{
    if (l->ov_fn == NULL || desk_rect_empty(l->ov)) {
        return (espix_rect_t){ 0, 0, 0, 0 };
    }
    return (espix_rect_t){ l->x + l->ov.x, l->y + l->ov.y, l->ov.w, l->ov.h };
}

/* ------------------------------------------------------------------ */
/* Damage                                                              */
/* ------------------------------------------------------------------ */

/* Under the desktop lock. Nearby rectangles merge; a full list merges where it costs least. */
void comp_damage(espix_rect_t r)
{
    const int cw = desk_canvas_w();
    const int ch = desk_canvas_h();

    r = desk_rect_meet(r, (espix_rect_t){ 0, 0, cw, ch });
    if (desk_rect_empty(r)) {
        return;
    }
    for (int i = 0; i < s_ndmg; i++) {
        const espix_rect_t u = desk_rect_union(s_dmg[i], r);

        if (rect_area(u) <= rect_area(s_dmg[i]) + rect_area(r) + 64 * 64) {
            s_dmg[i] = u;
            return;
        }
    }
    if (s_ndmg < DAMAGE_MAX) {
        s_dmg[s_ndmg++] = r;
    } else {
        int     best = 0;
        int64_t grow = INT64_MAX;

        for (int i = 0; i < s_ndmg; i++) {
            const int64_t g = rect_area(desk_rect_union(s_dmg[i], r)) - rect_area(s_dmg[i]);
            if (g < grow) {
                grow = g;
                best = i;
            }
        }
        s_dmg[best] = desk_rect_union(s_dmg[best], r);
    }
    desk_wake();
}

void comp_layer_damage(desk_layer_t *l, espix_rect_t r)
{
    if (l == NULL || l->hidden || desk_rect_empty(r)) {
        return;
    }
    desk_lock();
    const espix_rect_t lr = comp_layer_rect(l);
    comp_damage(desk_rect_meet((espix_rect_t){ l->x + r.x, l->y + r.y, r.w, r.h }, lr));
    desk_unlock();
}

bool comp_pending(void)
{
    return s_ndmg > 0;
}

/* ------------------------------------------------------------------ */
/* Cursor                                                              */
/* ------------------------------------------------------------------ */

/*
 * Pointer shapes: 'X' is white, and every pixel touching one is black, so each is a black
 * shape with a white rim inside a black ring, readable on any background. Drawn in a box a
 * pixel larger all round, the hotspot on the pointer.
 */
#define CUR_MAX_W 14
#define CUR_MAX_H 19
#define CUR_BW    (CUR_MAX_W + 2)
#define CUR_BH    (CUR_MAX_H + 2)

typedef struct {
    uint8_t     w, h, hx, hy;
    const char *rows[CUR_MAX_H];
} cur_shape_t;

static const cur_shape_t s_shapes[DESK_CUR_N] = {
    [DESK_CUR_ARROW] = { 12, 19, 0, 0, {
        "X...........",
        "XX..........",
        "X.X.........",
        "X..X........",
        "X...X.......",
        "X....X......",
        "X.....X.....",
        "X......X....",
        "X.......X...",
        "X........X..",
        "X.....XXXXX.",
        "X..X..X.....",
        "X.X.X..X....",
        "XX..X..X....",
        "X....X..X...",
        ".....X..X...",
        "......X..X..",
        "......X..X..",
        ".......XX...",
    } },
    [DESK_CUR_EW] = { 13, 7, 6, 3, {
        "...X.....X...",
        "..XX.....XX..",
        ".X..XXXXX..X.",
        "X...........X",
        ".X..XXXXX..X.",
        "..XX.....XX..",
        "...X.....X...",
    } },
    [DESK_CUR_NS] = { 7, 13, 3, 6, {
        "...X...",
        "..X.X..",
        ".X...X.",
        "XX...XX",
        "..X.X..",
        "..X.X..",
        "..X.X..",
        "..X.X..",
        "..X.X..",
        "XX...XX",
        ".X...X.",
        "..X.X..",
        "...X...",
    } },
    [DESK_CUR_NWSE] = { 13, 13, 6, 6, {
        "XXXXXX.......",
        "X...X........",
        "X..X.........",
        "X.X.X........",
        "XX.X.X.......",
        "X...X.X......",
        ".....X.X.....",
        "......X.X...X",
        ".......X.X.XX",
        "........X.X.X",
        ".........X..X",
        "........X...X",
        ".......XXXXXX",
    } },
    [DESK_CUR_NESW] = { 13, 13, 6, 6, {
        ".......XXXXXX",
        "........X...X",
        ".........X..X",
        "........X.X.X",
        ".......X.X.XX",
        "......X.X...X",
        ".....X.X.....",
        "X...X.X......",
        "XX.X.X.......",
        "X.X.X........",
        "X..X.........",
        "X...X........",
        "XXXXXX.......",
    } },
};

static uint16_t      s_fill[CUR_BH];
static uint16_t      s_edge[CUR_BH];
static desk_cursor_t s_shape;
static bool          s_cur_built;
static bool          s_cur_on;          /* placed, and the canvas has its shape */
static bool          s_cur_hidden;      /* concealed until the pointer next moves */
static int           s_cx, s_cy;

static bool shape_bit(const cur_shape_t *sh, int bx, int by)
{
    const int x = bx - 1, y = by - 1;

    return x >= 0 && x < sh->w && y >= 0 && y < sh->h && sh->rows[y][x] == 'X';
}

static void cursor_build(void)
{
    const cur_shape_t *sh = &s_shapes[s_shape];

    for (int by = 0; by < CUR_BH; by++) {
        uint16_t f = 0, e = 0;

        for (int bx = 0; bx < CUR_BW; bx++) {
            const uint16_t bit = 1u << (CUR_BW - 1 - bx);

            if (shape_bit(sh, bx, by)) {
                f |= bit;
                continue;
            }
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (shape_bit(sh, bx + dx, by + dy)) {
                        e |= bit;
                    }
                }
            }
        }
        s_fill[by] = f;
        s_edge[by] = e;
    }
    s_cur_built = true;
}

/* Where the cursor's box is on the canvas. */
static espix_rect_t cursor_box(void)
{
    const cur_shape_t *sh = &s_shapes[s_shape];

    return (espix_rect_t){ s_cx - sh->hx - 1, s_cy - sh->hy - 1, sh->w + 2, sh->h + 2 };
}

/* The shape as the canvas holds it: 'X' white, its neighbours black, the rest clear. Canvas lock held. */
static void cursor_shape_put(espix_canvas_t *c)
{
    const cur_shape_t *sh = &s_shapes[s_shape];
    const int          w  = sh->w + 2, h = sh->h + 2;
    espix_px_t         px[CUR_BW * CUR_BH];
    uint8_t            mask[CUR_BW * CUR_BH];

    if (!s_cur_built) {
        cursor_build();
    }
    for (int by = 0; by < h; by++) {
        for (int bx = 0; bx < w; bx++) {
            const uint16_t bit = 1u << (CUR_BW - 1 - bx);
            px[by * w + bx]   = (s_fill[by] & bit) ? 0xFFFF : 0x0000;
            mask[by * w + bx] = ((s_fill[by] | s_edge[by]) & bit) != 0;
        }
    }
    espix_canvas_cursor_shape(c, w, h, sh->hx + 1, sh->hy + 1, px, mask);
}

/* The canvas told where the pointer is and whether it shows; each backend draws it. Canvas lock held. */
static void cursor_put(espix_canvas_t *c)
{
    if (s_cur_on) {
        espix_canvas_cursor_at(c, s_cx, s_cy, !s_cur_hidden);
    }
}

void comp_cursor_move(int x, int y)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c == NULL) {
        return;
    }
    const int cw = espix_canvas_width(c);
    const int ch = espix_canvas_height(c);

    x = (x < 0) ? 0 : (x >= cw) ? cw - 1 : x;
    y = (y < 0) ? 0 : (y >= ch) ? ch - 1 : y;
    if (x == s_cx && y == s_cy && s_cur_on && !s_cur_hidden) {
        return;
    }
    espix_canvas_lock(c);
    if (!s_cur_on) {
        cursor_shape_put(c);
        s_cur_on = true;
    }
    s_cx         = x;
    s_cy         = y;
    s_cur_hidden = false;
    cursor_put(c);
    espix_canvas_unlock(c);
}

void comp_cursor_shape(desk_cursor_t shape)
{
    espix_canvas_t *c = espix_display_canvas();

    if (shape == s_shape || shape >= DESK_CUR_N) {
        return;
    }
    s_shape     = shape;
    s_cur_built = false;
    if (c == NULL || !s_cur_on) {
        return;
    }
    espix_canvas_lock(c);
    cursor_shape_put(c);
    espix_canvas_unlock(c);
}

void comp_cursor_pos(int *x, int *y)
{
    *x = s_cx;
    *y = s_cy;
}

void comp_cursor_conceal(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c == NULL) {
        return;
    }
    desk_lock();
    espix_canvas_lock(c);
    s_cur_hidden = true;
    cursor_put(c);
    espix_canvas_unlock(c);
    desk_unlock();
}

/* ------------------------------------------------------------------ */
/* Composition                                                         */
/* ------------------------------------------------------------------ */

/* The layer's own pixels in `r`: its surface's, and its rim beyond them. */
static void layer_pixels(espix_canvas_t *c, desk_layer_t *l, espix_rect_t r)
{
    const espix_rect_t sr = { l->x, l->y, espix_surface_width(l->surf), espix_surface_height(l->surf) };
    const espix_rect_t in = desk_rect_meet(r, sr);
    espix_rect_t       rest[4];

    if (!desk_rect_empty(in)) {
        espix_canvas_blit_surface_rect(c, l->x, l->y, l->surf,
                                       (espix_rect_t){ in.x - l->x, in.y - l->y, in.w, in.h });
    }
    for (size_t i = desk_rect_inside(r, sr) ? 0 : desk_rect_cut(r, sr, rest); i > 0; i--) {
        espix_canvas_fill(c, rest[i - 1], l->rim);
    }
}

/* One layer's share of `r`: its pixels, its overlay over them, and what goes over that. */
static void layer_compose(espix_canvas_t *c, desk_layer_t *l, espix_rect_t r)
{
    const espix_rect_t lr = desk_rect_meet(r, comp_layer_rect(l));

    if (desk_rect_empty(lr)) {
        return;
    }
    const espix_rect_t ov = layer_ov(l);
    const espix_rect_t oc = desk_rect_meet(lr, ov);
    espix_rect_t       parts[4];
    size_t             np = 1;

    parts[0] = lr;
    if (!desk_rect_empty(oc)) {
        np = desk_rect_cut(lr, oc, parts);
    }
    for (size_t i = 0; i < np; i++) {
        layer_pixels(c, l, parts[i]);
    }
    if (desk_rect_empty(oc)) {
        return;
    }
    l->ov_fn(l->ov_ctx, c, ov.x, ov.y, oc);
    espix_canvas_damage(c, oc);

    const espix_rect_t over = desk_rect_meet(oc, (espix_rect_t){ l->x + l->ov_over.x,
                                                                 l->y + l->ov_over.y,
                                                                 l->ov_over.w, l->ov_over.h });
    if (!desk_rect_empty(over)) {
        layer_pixels(c, l, over);
    }
}

/* A window's bounds while its edge is dragged, drawn over everything but the cursor. */
#define OUTLINE_W 2
static espix_rect_t s_outline;

/* The outline's four strips. */
static int outline_strips(espix_rect_t o, espix_rect_t out[4])
{
    if (desk_rect_empty(o)) {
        return 0;
    }
    out[0] = (espix_rect_t){ o.x, o.y, o.w, OUTLINE_W };
    out[1] = (espix_rect_t){ o.x, o.y + o.h - OUTLINE_W, o.w, OUTLINE_W };
    out[2] = (espix_rect_t){ o.x, o.y, OUTLINE_W, o.h };
    out[3] = (espix_rect_t){ o.x + o.w - OUTLINE_W, o.y, OUTLINE_W, o.h };
    return 4;
}

void comp_outline(espix_rect_t r)
{
    espix_rect_t st[4];

    desk_lock();
    for (int i = outline_strips(s_outline, st); i > 0; i--) {
        comp_damage(st[i - 1]);
    }
    s_outline = r;
    for (int i = outline_strips(s_outline, st); i > 0; i--) {
        comp_damage(st[i - 1]);
    }
    desk_unlock();
}

static void outline_draw(espix_canvas_t *c, espix_rect_t r)
{
    espix_rect_t st[4];

    for (int i = outline_strips(s_outline, st); i > 0; i--) {
        const espix_rect_t m = desk_rect_meet(st[i - 1], r);
        if (!desk_rect_empty(m)) {
            espix_canvas_fill(c, m, lv_color_to_u16(desk_pal.title_focus));
        }
    }
}

#define FRAG_MAX 32

/* Layers below `top` over f, bottom first: for a region that could not be kept as a fragment. */
static void paint_below(espix_canvas_t *c, int top, espix_rect_t f)
{
    espix_canvas_fill(c, f, lv_color_to_u16(desk_pal.desktop));
    for (int j = 0; j < top; j++) {
        if (!s_layers[j]->hidden) {
            layer_compose(c, s_layers[j], f);
        }
    }
}

/*
 * Top layer first, each given only what no layer above it covers: every layer is opaque, so each
 * canvas pixel is written once, where drawing bottom-up wrote a pixel once per layer over it.
 */
static void repair(espix_canvas_t *c, espix_rect_t r)
{
    espix_rect_t frag[FRAG_MAX], next[FRAG_MAX];
    size_t       nf = 1;

    frag[0] = r;
    for (int i = s_n - 1; i >= 0 && nf > 0; i--) {
        desk_layer_t      *l  = s_layers[i];
        const espix_rect_t lr = comp_layer_rect(l);
        size_t             nn = 0;

        if (l->hidden) {
            continue;
        }
        for (size_t k = 0; k < nf; k++) {
            espix_rect_t parts[4];
            size_t       np = 1;

            parts[0] = frag[k];
            if (desk_rect_overlap(frag[k], lr)) {
                layer_compose(c, l, desk_rect_meet(frag[k], lr));
                np = desk_rect_cut(frag[k], lr, parts);
            }
            for (size_t j = 0; j < np; j++) {
                if (nn < FRAG_MAX) {
                    next[nn++] = parts[j];
                } else {
                    paint_below(c, i, parts[j]);
                }
            }
        }
        memcpy(frag, next, nn * sizeof(frag[0]));
        nf = nn;
    }
    for (size_t k = 0; k < nf; k++) {
        espix_canvas_fill(c, frag[k], lv_color_to_u16(desk_pal.desktop));
    }
    outline_draw(c, r);
}

/* What a viewer may take as a JPEG instead of pixels: the top window's overlay, if clear. */
static size_t photo_jpeg(void *ctx, uint8_t *out, size_t cap)
{
    desk_layer_t      *l  = ctx;
    const espix_rect_t cb = cursor_box();

    if (l->ov_jpeg == NULL || !desk_rect_empty(l->ov_over)
        || (s_cur_on && !s_cur_hidden && desk_rect_overlap(cb, layer_ov(l)))) {
        return 0;
    }
    return l->ov_jpeg(l->ov_ctx, out, cap);
}

static void photo_publish(espix_canvas_t *c)
{
    const int    i  = layer_index(comp_layer_top(DESK_BAND_WIN));
    espix_rect_t ov = (i >= 0) ? layer_ov(s_layers[i]) : (espix_rect_t){ 0, 0, 0, 0 };
    bool         clear = !desk_rect_empty(ov);

    for (int k = i + 1; clear && k < s_n; k++) {
        clear = s_layers[k]->hidden || !desk_rect_overlap(comp_layer_rect(s_layers[k]), ov);
    }
    if (desk_rect_empty(ov)) {
        espix_canvas_set_photo(c, ov, NULL, NULL);
        return;
    }
    espix_canvas_set_photo(c, ov, clear ? photo_jpeg : NULL, s_layers[i]);
}

void comp_flush(void)
{
    espix_canvas_t *c = espix_display_canvas();

    desk_lock();
    if (c == NULL || !desk_on_screen() || s_ndmg == 0) {
        s_ndmg = 0;
        desk_unlock();
        return;
    }
    espix_rect_t dmg[DAMAGE_MAX];
    const int    n = s_ndmg;

    memcpy(dmg, s_dmg, sizeof(dmg[0]) * (size_t)n);
    s_ndmg = 0;

    espix_canvas_lock(c);
    for (int i = 0; i < n; i++) {
        repair(c, dmg[i]);
    }
    photo_publish(c);
    cursor_put(c);                      /* again, after another owner had the screen */
    espix_canvas_unlock(c);
    desk_unlock();
}

void comp_repaint(void)
{
    desk_lock();
    s_ndmg = 0;
    comp_damage((espix_rect_t){ 0, 0, desk_canvas_w(), desk_canvas_h() });
    desk_unlock();
}

void comp_resized(void)
{
    s_cx     = (s_cx >= desk_canvas_w()) ? desk_canvas_w() - 1 : s_cx;
    s_cy     = (s_cy >= desk_canvas_h()) ? desk_canvas_h() - 1 : s_cy;
    comp_repaint();
}

void comp_reset(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c != NULL) {
        espix_canvas_lock(c);
        espix_canvas_set_photo(c, (espix_rect_t){ 0, 0, 0, 0 }, NULL, NULL);
        espix_canvas_set_hole(c, (espix_rect_t){ 0, 0, 0, 0 });
        espix_canvas_cursor_at(c, s_cx, s_cy, false);
        espix_canvas_unlock(c);
    }
    s_n          = 0;
    s_ndmg       = 0;
    s_drag       = NULL;
    s_drag_owed  = false;
    s_body_stale = false;
    s_outline    = (espix_rect_t){ 0, 0, 0, 0 };
    s_shape      = DESK_CUR_ARROW;
    s_cur_built  = false;
    s_cur_on     = false;
    s_cur_hidden = false;
}

/*
 * Pixels the layer's owner moved within its own surface, by dy rows, landing in `r` (layer
 * coordinates), after a comp_flush() from the rows as they were. Where nothing covers it the
 * canvas slides them too and a viewer is told to copy; otherwise they are damage like any other.
 */
void comp_layer_scrolled(desk_layer_t *l, espix_rect_t r, int dy)
{
    espix_canvas_t *c = espix_display_canvas();

    desk_lock();
    const espix_rect_t lr  = comp_layer_rect(l);
    const espix_rect_t dst = { lr.x + r.x, lr.y + r.y, r.w, r.h };
    const espix_rect_t src = { dst.x, dst.y - dy, dst.w, dst.h };
    const espix_rect_t scr = { 0, 0, desk_canvas_w(), desk_canvas_h() };
    bool               clear = c != NULL && !l->hidden && desk_on_screen()
                               && desk_rect_inside(dst, scr) && desk_rect_inside(src, scr)
                               && desk_rect_empty(desk_rect_meet(desk_rect_union(dst, src), layer_ov(l)));

    for (int k = layer_index(l) + 1; clear && k < s_n; k++) {
        clear = s_layers[k]->hidden || !desk_rect_overlap(comp_layer_rect(s_layers[k]), desk_rect_union(dst, src));
    }
    if (!clear) {
        comp_layer_damage(l, r);
        desk_unlock();
        return;
    }
    espix_canvas_lock(c);
    espix_canvas_move(c, dst, src.x, src.y);
    espix_canvas_unlock(c);
    desk_unlock();
}

/* ------------------------------------------------------------------ */
/* Moves                                                               */
/* ------------------------------------------------------------------ */

void comp_drag_begin(desk_layer_t *l)
{
    s_drag      = l;
    s_drag_at   = 0;
    s_drag_owed = false;
}

/*
 * What a lazy drag left out of the canvas, once it is over: quietly, as the viewer has it by its
 * copies -- unless a whole canvas went out meanwhile, stale there, which it then has to be sent.
 */
static void body_settle(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (!s_body_stale) {
        return;
    }
    s_body_stale = false;
    if (c == NULL || !desk_on_screen()) {
        return;
    }
    desk_lock();
    espix_canvas_lock(c);
    const bool sent_stale = espix_canvas_full_reads(c) != s_body_full;
    espix_canvas_set_hole(c, (espix_rect_t){ 0, 0, 0, 0 });
    espix_canvas_unlock(c);
    if (sent_stale) {
        comp_damage(s_body);
        comp_flush();
        desk_unlock();
        return;
    }
    espix_rect_t owed[ESPIX_DISPLAY_DAMAGE_MAX], fresh[ESPIX_DISPLAY_DAMAGE_MAX];

    espix_canvas_lock(c);
    const size_t no = espix_canvas_damage_take(c, owed, ESPIX_DISPLAY_DAMAGE_MAX);
    repair(c, s_body);
    const size_t nf = espix_canvas_damage_take(c, fresh, ESPIX_DISPLAY_DAMAGE_MAX);
    for (size_t i = 0; i < no; i++) {
        espix_canvas_damage(c, owed[i]);
    }
    for (size_t i = 0; i < nf; i++) {
        espix_rect_t parts[4];

        for (size_t k = desk_rect_cut(fresh[i], s_body, parts); k > 0; k--) {
            espix_canvas_damage(c, parts[k - 1]);
        }
    }
    espix_canvas_unlock(c);
    desk_unlock();
}

void comp_drag_end(void)
{
    desk_layer_t *l = s_drag;

    /* The last motion, now and still as a drag's, so what it leaves stale is where the drag ended. */
    if (l != NULL && s_drag_owed) {
        s_drag_at = 0;
        comp_layer_move(l, s_drag_x, s_drag_y);
    }
    s_drag      = NULL;
    s_drag_owed = false;
    body_settle();
}

uint32_t comp_drag_tick(void)
{
    if (s_drag == NULL || !s_drag_owed) {
        return UINT32_MAX;
    }
    const int64_t left = s_drag_at + DRAG_TICK_US - esp_timer_get_time();

    if (left > 0) {
        return (uint32_t)((left + 999) / 1000);
    }
    comp_layer_move(s_drag, s_drag_x, s_drag_y);
    return UINT32_MAX;
}

/*
 * The copy a viewer is told to make: the layer where the viewer last saw it, clipped to the
 * screen and kept clear of anything stacked above it, carried by the move. False when the
 * layer is not on top or something above it is in the way, which sends pixels instead.
 */
static bool move_copy(const desk_layer_t *l, espix_rect_t from, int x, int y,
                      espix_rect_t *src, espix_rect_t *dst)
{
    const int i = layer_index(l);
    int       bottom = desk_canvas_h();

    for (int k = i + 1; k < s_n; k++) {
        const desk_layer_t *a  = s_layers[k];
        const espix_rect_t  ar = comp_layer_rect(a);

        if (a->hidden) {
            continue;
        }
        if (a->band == DESK_BAND_WIN) {
            return false;
        }
        /* A bar along the bottom: the copy stays above it. */
        if (ar.x <= 0 && ar.x + ar.w >= desk_canvas_w() && ar.y + ar.h >= desk_canvas_h()) {
            bottom = (ar.y < bottom) ? ar.y : bottom;
        } else if (desk_rect_overlap(ar, desk_rect_union(from, comp_layer_rect(l)))) {
            return false;
        }
    }
    *src = desk_rect_meet(from, (espix_rect_t){ 0, 0, desk_canvas_w(), bottom });
    *dst = (espix_rect_t){ src->x + (x - from.x), src->y + (y - from.y), src->w, src->h };
    if (dst->y + dst->h > bottom) {
        const int cut = dst->y + dst->h - bottom;
        src->h -= cut;
        dst->h -= cut;
    }
    if (dst->x < 0 || dst->x + dst->w > desk_canvas_w()) {
        const int lcut = (dst->x < 0) ? -dst->x : 0;
        const int rcut = (dst->x + dst->w > desk_canvas_w()) ? dst->x + dst->w - desk_canvas_w() : 0;
        src->x += lcut;
        dst->x += lcut;
        src->w -= lcut + rcut;
        dst->w -= lcut + rcut;
    }
    return !desk_rect_empty(*src) && !desk_rect_empty(*dst);
}

/*
 * The move's note first, carrying what the viewer was owed under the source; then both places
 * composited, damaged everywhere but the copy's destination, which the copy brings. One hold of
 * the canvas lock, so the encoder never takes the pixels without the note.
 *
 * `lazy`, for a drag whose viewer draws the pointer and takes copies: the destination is not composited either.
 * The viewer has those pixels by the copy and the encoder reads only damage, so the window's body
 * -- most of a motion's cost where a CPU composites -- waits for the drop (body_settle()). Where
 * the encoder draws the pointer it reads the canvas under it, which would be stale there.
 */
static void flush_moved(espix_canvas_t *c, espix_rect_t src, espix_rect_t dst, bool lazy)
{
    espix_rect_t owed[ESPIX_DISPLAY_DAMAGE_MAX], fresh[ESPIX_DISPLAY_DAMAGE_MAX], dmg[DAMAGE_MAX];
    const int    n = s_ndmg;

    memcpy(dmg, s_dmg, sizeof(dmg[0]) * (size_t)n);
    s_ndmg = 0;

    espix_canvas_lock(c);
    espix_canvas_moved(c, dst, src.x, src.y);
    const size_t no = espix_canvas_damage_take(c, owed, ESPIX_DISPLAY_DAMAGE_MAX);
    espix_canvas_set_hole(c, lazy ? dst : (espix_rect_t){ 0, 0, 0, 0 });
    for (int i = 0; i < n; i++) {
        espix_rect_t parts[4];
        size_t       np = 1;

        parts[0] = dmg[i];
        if (lazy) {
            np = desk_rect_cut(dmg[i], dst, parts);
        }
        for (size_t k = 0; k < np; k++) {
            repair(c, parts[k]);
        }
    }
    if (lazy) {
        /* What is owed inside it -- carried there by the note -- the encoder reads from the canvas. */
        for (size_t i = 0; i < no; i++) {
            const espix_rect_t in = desk_rect_meet(owed[i], dst);
            if (!desk_rect_empty(in)) {
                repair(c, in);
            }
        }
        if (!s_body_stale) {
            s_body_full = espix_canvas_full_reads(c);
        }
        s_body_stale = true;
        s_body       = dst;
    }
    const size_t nf = espix_canvas_damage_take(c, fresh, ESPIX_DISPLAY_DAMAGE_MAX);
    for (size_t i = 0; i < no; i++) {
        espix_canvas_damage(c, owed[i]);
    }
    for (size_t i = 0; i < nf; i++) {
        espix_rect_t parts[4];

        for (size_t k = desk_rect_cut(fresh[i], dst, parts); k > 0; k--) {
            espix_canvas_damage(c, parts[k - 1]);
        }
    }
    photo_publish(c);
    cursor_put(c);
    espix_canvas_unlock(c);
}

void comp_layer_move(desk_layer_t *l, int x, int y)
{
    if (l == NULL) {
        return;
    }
    desk_lock();
    const bool dragged = (l == s_drag);

    if (dragged) {
        s_drag_owed = false;
    }
    if (l->x == x && l->y == y) {
        desk_unlock();
        return;
    }
    /* A drag's motions inside one tick are one: owed, and the layer stays where it is shown. */
    if (dragged && esp_timer_get_time() - s_drag_at < DRAG_TICK_US) {
        s_drag_owed = true;
        s_drag_x    = x;
        s_drag_y    = y;
        desk_unlock();
        return;
    }
    if (l->hidden) {
        l->x = x;
        l->y = y;
        desk_unlock();
        return;
    }
    /* What was owed before goes where the viewer last saw the layer, so the move's note carries it. */
    comp_flush();

    const espix_rect_t from = comp_layer_rect(l);
    espix_rect_t       src, dst;

    l->x = x;
    l->y = y;
    const bool copy = move_copy(l, from, x, y, &src, &dst);

    if (dragged) {
        s_drag_at = esp_timer_get_time();
    }
    comp_damage(desk_rect_union(from, comp_layer_rect(l)));

    espix_canvas_t *c = espix_display_canvas();
    if (copy && c != NULL && desk_on_screen()) {
        flush_moved(c, src, dst, dragged && espix_canvas_drag_is_remote(c));
    } else {
        comp_flush();
    }
    desk_unlock();
}
