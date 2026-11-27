/*
 * Apps' windows: an espix_gfx app's content in a desktop window (espix_gfx_wm.h). The
 * desktop draws the frame, and keeps only that; the content is an overlay drawn from the
 * app's buffer, as a video's frames are, and its pointer and keys go to the app.
 *
 * The app's handle is an id, not a pointer: a close the app asks for can reach the task
 * after the desktop has already closed the window itself.
 */

#include <stdlib.h>

#include "espix_gfx.h"
#include "espix_gfx_wm.h"
#include "espix_kernel.h"

#include "desk.h"

#define TAG "desktop"

/* The content an app gets when it names no size. */
#define DEFAULT_W 640
#define DEFAULT_H 400

typedef struct appwin {
    uint32_t         id;
    desk_win_t      *w;
    espix_gfx_win_t *c;
    bool             closing;       /* the app's close: it is not told */
    bool             owed;          /* a commit taken, its FRAME not yet asked for */
    struct appwin   *next;
} appwin_t;

static appwin_t *s_apps;
static uint32_t  s_next_id = 1;

static appwin_t *find(uint32_t id)
{
    appwin_t *a = s_apps;
    while (a != NULL && a->id != id) {
        a = a->next;
    }
    return a;
}

static void forget(appwin_t *a)
{
    appwin_t **pp = &s_apps;
    while (*pp != NULL && *pp != a) {
        pp = &(*pp)->next;
    }
    if (*pp != NULL) {
        *pp = a->next;
    }
    free(a);
}

/* ------------------------------------------------------------------ */
/* The window                                                          */
/* ------------------------------------------------------------------ */

static void draw(void *ctx, espix_canvas_t *c, int x, int y, espix_rect_t clip)
{
    appwin_t *a = ctx;

    (void)espix_gfx_win_draw(a->c, c, x, y, clip, lv_color_to_u16(desk_pal.win_bg));
}

/* The content is the overlay, all of it. */
static void cover(appwin_t *a)
{
    const espix_rect_t cr = desk_win_content_rect(a->w);

    desk_win_set_overlay(a->w, (espix_rect_t){ 0, 0, cr.w, cr.h }, draw, NULL, a);
}

static bool on_key(desk_win_t *w, uint32_t keysym, bool down, void *ctx)
{
    (void)w;
    appwin_t                 *a  = ctx;
    const espix_input_event_t ev = { .kind = ESPIX_INPUT_KEY, .keysym = keysym, .down = down };

    espix_gfx_win_input(a->c, &ev);
    return true;
}

static void on_pointer(desk_win_t *w, int x, int y, uint8_t buttons, void *ctx)
{
    (void)w;
    appwin_t                 *a  = ctx;
    const espix_input_event_t ev = { .kind = ESPIX_INPUT_POINTER, .x = (int16_t)x, .y = (int16_t)y,
                                     .buttons = buttons };

    espix_gfx_win_input(a->c, &ev);
}

static void on_focus(desk_win_t *w, bool on, void *ctx)
{
    (void)w;
    appwin_t                 *a  = ctx;
    const espix_input_event_t ev = { .kind = ESPIX_INPUT_FOCUS, .x = on };

    espix_gfx_win_input(a->c, &ev);
}

static void on_leave(desk_win_t *w, void *ctx)
{
    (void)w;
    appwin_t                 *a  = ctx;
    const espix_input_event_t ev = { .kind = ESPIX_INPUT_LEAVE };

    espix_gfx_win_input(a->c, &ev);
}

/* The user resizes it (an edge, maximise): the app gets a buffer the new size, or the window keeps its own. */
static bool on_resizing(desk_win_t *w, int cw, int ch, void *ctx)
{
    (void)w;
    appwin_t *a = ctx;

    return espix_gfx_win_resize(a->c, cw, ch);
}

static void on_resized(desk_win_t *w, void *ctx)
{
    (void)w;
    cover(ctx);
}

static bool on_close_request(desk_win_t *w, void *ctx)
{
    (void)w;
    appwin_t *a = ctx;

    espix_gfx_win_close_request(a->c);
    return true;
}

/* The window is going: the app's close, or the desktop's (stopping). */
static void on_close(desk_win_t *w, void *ctx)
{
    appwin_t *a = ctx;

    desk_win_set_overlay(w, (espix_rect_t){ 0, 0, 0, 0 }, NULL, NULL, NULL);
    if (!a->closing) {
        espix_gfx_win_lost(a->c);
    }
    forget(a);
}

static const desk_win_ops_t s_ops = {
    .key           = on_key,
    .close         = on_close,
    .resizing      = on_resizing,
    .resized       = on_resized,
    .close_request = on_close_request,
    .pointer       = on_pointer,
    .focus         = on_focus,
    .leave         = on_leave,
};

/* ------------------------------------------------------------------ */
/* What espix_gfx calls                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    espix_gfx_win_t *c;
    const char      *title;
    int              w, h;
    unsigned         flags;
    uint32_t         id;
} open_req_t;

static void open_call(void *arg)
{
    open_req_t *r = arg;

    if (!desk_on_screen()) {
        return;
    }
    appwin_t *a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return;
    }
    a->c = r->c;
    a->w = desk_win_new_frame(r->title, r->w > 0 ? r->w : DEFAULT_W, r->h > 0 ? r->h : DEFAULT_H, &s_ops, a);
    if (a->w == NULL) {
        free(a);
        return;
    }
    if (r->flags & ESPIX_GFX_FIXED) {
        desk_win_set_fixed(a->w);
    }
    cover(a);
    const espix_rect_t cr = desk_win_content_rect(a->w);
    a->id   = s_next_id++;
    a->next = s_apps;
    s_apps  = a;
    r->w    = cr.w;
    r->h    = cr.h;
    r->id   = a->id;
}

static void *wm_open(espix_gfx_win_t *c, const char *title, int *w, int *h, unsigned flags)
{
    open_req_t r = { c, title, *w, *h, flags, 0 };

    if (!desk_run_sync(open_call, &r) || r.id == 0) {
        return NULL;
    }
    *w = r.w;
    *h = r.h;
    return (void *)(uintptr_t)r.id;
}

static void wm_wake(void)
{
    desk_wake();
}

static void close_call(void *arg)
{
    appwin_t *a = find((uint32_t)(uintptr_t)arg);

    if (a != NULL) {
        a->closing = true;
        desk_win_close(a->w);
    }
}

static void wm_close(void *win)
{
    (void)desk_run_sync(close_call, win);
}

typedef struct {
    uint32_t id;
    int      min_w, min_h, max_w, max_h;
} hints_req_t;

static void hints_call(void *arg)
{
    const hints_req_t *r = arg;
    appwin_t          *a = find(r->id);

    if (a != NULL) {
        desk_win_set_limits(a->w, r->min_w, r->min_h, r->max_w, r->max_h);
    }
}

static void wm_hints(void *win, int min_w, int min_h, int max_w, int max_h)
{
    hints_req_t r = { (uint32_t)(uintptr_t)win, min_w, min_h, max_w, max_h };

    (void)desk_run_sync(hints_call, &r);
}

static const espix_gfx_wm_t s_wm = {
    .open  = wm_open,
    .wake  = wm_wake,
    .close = wm_close,
    .hints = wm_hints,
};

/* ------------------------------------------------------------------ */
/* The desktop's side                                                  */
/* ------------------------------------------------------------------ */

void appwin_start(void)
{
    espix_gfx_wm_set(&s_wm);
}

/* Before the windows close, so no app opens one meanwhile. */
void appwin_stop(void)
{
    espix_gfx_wm_set(NULL);
}

void appwin_turn(void)
{
    for (appwin_t *a = s_apps; a != NULL; a = a->next) {
        espix_rect_t r;
        if (espix_gfx_win_damage(a->c, &r)) {
            desk_win_damage(a->w, r);
            a->owed = true;
        }
    }
}

/* After composing: a commit now on the canvas earns its app a FRAME once the display takes it.
 * A hidden window's waits until it is shown, so an app nobody can see stops drawing. */
void appwin_flushed(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c == NULL || !desk_on_screen()) {
        return;
    }
    for (appwin_t *a = s_apps; a != NULL; a = a->next) {
        if (a->owed && !desk_win_hidden(a->w)) {
            a->owed = false;
            espix_gfx_win_composited(a->c, espix_canvas_seq(c));
        }
    }
}
