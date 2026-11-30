/*
 * Input: the pointer goes to the layer under it, in that layer's coordinates, and keys go
 * to the focused window. A press belongs to the layer it landed on until the release, even
 * if the pointer leaves it, so a button always hears it was let go.
 *
 * Click to focus: a press focuses and raises the window it lands on. A press on a title
 * bar's empty part drags the window, and a double press there maximises it.
 */

#include "esp_timer.h"

#include "desk.h"

/* RFB's button mask: left, middle, right, then the wheel's two directions. */
#define BTN_LEFT   0x01
#define BTN_MOUSE  0x07
#define WHEEL_UP   0x08
#define WHEEL_DOWN 0x10

#define DBLCLICK_US (400 * 1000)

static uint8_t       s_buttons;
static uint8_t       s_wheel;
static desk_layer_t *s_press;           /* who took the press */
static bool          s_press_owner;     /* the press is the window owner's, not LVGL's */
static desk_layer_t *s_hover;           /* who the pointer is over */
static desk_win_t   *s_in_owner;        /* the window whose owner's content it is over */
static desk_win_t   *s_drag;
static int           s_grab_x, s_grab_y;
static desk_win_t   *s_title_win;       /* the last title press, for a double one */
static int64_t       s_title_us;
static desk_win_t   *s_resize;          /* the window whose edge is held */
static int           s_edges;           /* which: DESK_EDGE_* */
static espix_rect_t  s_rs_from, s_rs_to;

void input_reset(void)
{
    s_buttons   = 0;
    s_wheel     = 0;
    s_press     = NULL;
    s_press_owner = false;
    s_hover     = NULL;
    s_in_owner  = NULL;
    s_drag      = NULL;
    s_title_win = NULL;
    s_resize    = NULL;
}

void input_forget(desk_layer_t *l)
{
    if (s_press == l) {
        s_press = NULL;
    }
    if (s_hover == l) {
        s_hover = NULL;
    }
    if (s_in_owner != NULL && desk_win_layer(s_in_owner) == l) {
        s_in_owner = NULL;
    }
    if (s_drag != NULL && desk_win_layer(s_drag) == l) {
        s_drag = NULL;
    }
    if (s_title_win != NULL && desk_win_layer(s_title_win) == l) {
        s_title_win = NULL;
    }
    if (s_resize != NULL && desk_win_layer(s_resize) == l) {
        s_resize = NULL;
        comp_outline((espix_rect_t){ 0, 0, 0, 0 });
    }
}

/* The LVGL display a layer draws with: a window's, or the shell's own. */
static lv_display_t *layer_display(desk_layer_t *l)
{
    if (l == NULL) {
        return NULL;
    }
    if (comp_layer_band(l) == DESK_BAND_WIN) {
        desk_win_t *w = desk_win_of_layer(l);
        return (w != NULL) ? desk_win_display(w) : NULL;
    }
    return comp_layer_owner(l);
}

static void feed(desk_layer_t *l, int x, int y, bool down)
{
    lv_display_t      *d = layer_display(l);
    const espix_rect_t r = comp_layer_rect(l);

    if (d != NULL) {
        espix_lv_pointer_feed(d, x - r.x, y - r.y, down);
    }
}

/* Is (x, y) a window's content whose owner takes the pointer? Its window, or NULL. */
static desk_win_t *owner_at(desk_layer_t *l, int x, int y)
{
    desk_win_t *w = desk_win_of_layer(l);

    if (w == NULL) {
        return NULL;
    }
    const espix_rect_t r = comp_layer_rect(l);
    return desk_win_takes_pointer(w, x - r.x, y - r.y) ? w : NULL;
}

static void to_owner(desk_layer_t *l, int x, int y, uint8_t buttons)
{
    const espix_rect_t r = comp_layer_rect(l);
    desk_win_pointer(desk_win_of_layer(l), x - r.x, y - r.y, buttons);
}

/* The pointer is over w's owner's content, or none: the one it was over is told it left. */
static void owner_hover(desk_win_t *w)
{
    if (w != s_in_owner && s_in_owner != NULL) {
        desk_win_leave(s_in_owner);
    }
    s_in_owner = w;
}

/* Off the layer: what it hovered is left. */
static void leave(desk_layer_t *l)
{
    lv_display_t *d = layer_display(l);

    if (d != NULL) {
        espix_lv_pointer_feed(d, -1, -1, false);
    }
    desk_win_hover(desk_win_of_layer(l), -1, -1);
}

/* A window is kept reachable: a strip of it on screen, its title bar above the taskbar. */
static void drag_to(int x, int y)
{
    const espix_rect_t r  = desk_win_rect(s_drag);
    const int          cw = desk_canvas_w();
    int nx = x - s_grab_x;
    int ny = y - s_grab_y;

    if (nx + r.w < 32)                        { nx = 32 - r.w; }
    if (nx > cw - 32)                         { nx = cw - 32; }
    if (ny < 0)                               { ny = 0; }
    if (ny > shell_work_h() - DESK_TITLE_H)   { ny = shell_work_h() - DESK_TITLE_H; }
    comp_layer_move(desk_win_layer(s_drag), nx, ny);
}

static void title_press(desk_win_t *w, int x, int y)
{
    const int64_t now = esp_timer_get_time();

    if (w == s_title_win && now - s_title_us < DBLCLICK_US) {
        s_title_win = NULL;
        desk_win_toggle_max(w);
        return;
    }
    s_title_win = w;
    s_title_us  = now;

    const espix_rect_t r = desk_win_rect(w);
    s_drag   = w;
    s_grab_x = x - r.x;
    s_grab_y = y - r.y;
    comp_drag_begin(desk_win_layer(w));
}

static void wheel(int x, int y, uint8_t now)
{
    const uint8_t edge = now & ~s_wheel;

    s_wheel = now;
    if (edge == 0) {
        return;
    }
    desk_layer_t      *l = comp_layer_at(x, y);
    lv_display_t      *d = layer_display(l);
    const espix_rect_t r = comp_layer_rect(l);

    /* An owner's content gets the wheel with the pointer, as RFB's buttons. */
    if (d != NULL && s_press == NULL && owner_at(l, x, y) == NULL) {
        espix_lv_wheel(d, x - r.x, y - r.y, (edge & WHEEL_DOWN) ? 1 : -1);
    }
}

/* ------------------------------------------------------------------ */
/* Resizing by an edge: an outline while held, one resize at the release */
/* ------------------------------------------------------------------ */

static desk_cursor_t edge_cursor(int e)
{
    const bool h = (e & (DESK_EDGE_L | DESK_EDGE_R)) != 0;
    const bool v = (e & (DESK_EDGE_T | DESK_EDGE_B)) != 0;

    if (h && v) {
        return ((e & DESK_EDGE_L) != 0) == ((e & DESK_EDGE_T) != 0) ? DESK_CUR_NWSE : DESK_CUR_NESW;
    }
    return h ? DESK_CUR_EW : v ? DESK_CUR_NS : DESK_CUR_ARROW;
}

/* The window whose edge is at (x, y), its edges in *e; NULL for none. */
static desk_win_t *edge_at(int x, int y, int *e)
{
    desk_win_t *w = desk_win_of_layer(comp_layer_near(x, y, DESK_EDGE_OUT));

    *e = (w != NULL) ? desk_win_edges_at(w, x, y) : 0;
    return (*e != 0) ? w : NULL;
}

static int clampi(int v, int lo, int hi)
{
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static int mini(int a, int b) { return (a < b) ? a : b; }
static int maxi(int a, int b) { return (a > b) ? a : b; }

static void resize_to(int x, int y)
{
    const espix_rect_t f  = s_rs_from;
    const int          dx = x - s_grab_x, dy = y - s_grab_y;
    int                mw, mh, xw, xh;
    int                x1 = f.x, y1 = f.y, x2 = f.x + f.w, y2 = f.y + f.h;

    desk_win_min_size(s_resize, &mw, &mh);
    desk_win_max_size(s_resize, &xw, &xh);
    /* Within its limits, and on screen or no further off it than it already was. */
    if (s_edges & DESK_EDGE_L) {
        x1 = clampi(f.x + dx, maxi((f.x < 0) ? f.x : 0, x2 - xw), x2 - mw);
    }
    if (s_edges & DESK_EDGE_R) {
        x2 = clampi(f.x + f.w + dx, x1 + mw, mini((x2 > desk_canvas_w()) ? x2 : desk_canvas_w(), x1 + xw));
    }
    if (s_edges & DESK_EDGE_T) {
        y1 = clampi(f.y + dy, maxi((f.y < 0) ? f.y : 0, y2 - xh), y2 - mh);
    }
    if (s_edges & DESK_EDGE_B) {
        y2 = clampi(f.y + f.h + dy, y1 + mh, mini((y2 > shell_work_h()) ? y2 : shell_work_h(), y1 + xh));
    }
    s_rs_to = (espix_rect_t){ x1, y1, x2 - x1, y2 - y1 };
    comp_outline(s_rs_to);
}

static void resize_begin(desk_win_t *w, int e, int x, int y)
{
    shell_menu_show(false);
    desk_win_present(w);
    s_resize  = w;
    s_edges   = e;
    s_rs_from = s_rs_to = desk_win_rect(w);
    s_grab_x  = x;
    s_grab_y  = y;
    comp_outline(s_rs_from);
}

static void resize_end(void)
{
    desk_win_t        *w = s_resize;
    const espix_rect_t r = s_rs_to, f = s_rs_from;

    s_resize = NULL;
    comp_outline((espix_rect_t){ 0, 0, 0, 0 });
    if (r.x != f.x || r.y != f.y || r.w != f.w || r.h != f.h) {
        (void)desk_win_resize(w, r.x, r.y, r.w, r.h);
    }
}

static void pointer(int x, int y, uint8_t buttons)
{
    const bool was  = (s_buttons & BTN_MOUSE) != 0;
    const bool down = (buttons & BTN_MOUSE) != 0;

    comp_cursor_move(x, y);
    comp_cursor_pos(&x, &y);
    wheel(x, y, buttons & (WHEEL_UP | WHEEL_DOWN));
    s_buttons = buttons;

    if (s_resize != NULL) {
        if (down) {
            resize_to(x, y);
            return;
        }
        resize_end();
    }
    if (s_drag != NULL) {
        if (down) {
            drag_to(x, y);
        } else {
            s_drag = NULL;
            comp_drag_end();
        }
        return;
    }
    if (s_press != NULL) {
        desk_layer_t *l = s_press;
        const bool    o = s_press_owner;
        if (!down) {
            s_press       = NULL;
            s_press_owner = false;
        }
        if (o) {
            to_owner(l, x, y, buttons);
        } else {
            feed(l, x, y, down);
        }
        if (!down) {
            desk_layer_t *at = comp_layer_at(x, y);
            owner_hover((at != NULL) ? owner_at(at, x, y) : NULL);
        }
        return;
    }

    desk_layer_t *l = comp_layer_at(x, y);
    int           e;
    desk_win_t   *ew = edge_at(x, y, &e);

    owner_hover((l != NULL && e == 0) ? owner_at(l, x, y) : NULL);

    comp_cursor_shape(edge_cursor(e));
    if (ew != NULL && down && !was) {
        resize_begin(ew, e, x, y);
        return;
    }
    if (l != s_hover) {
        if (s_hover != NULL) {
            leave(s_hover);
        }
        s_hover = l;
    }
    if (l == NULL) {
        if (down && !was) {
            shell_menu_show(false);
            background_deselect();
        }
        return;
    }
    if (down && !was) {
        if (shell_menu_open() && !shell_menu_has(l) && l != shell_panel_layer()) {
            shell_menu_show(false);
            return;
        }
        desk_win_t *w = desk_win_of_layer(l);
        if (w != NULL) {
            desk_win_present(w);
            const espix_rect_t r = desk_win_rect(w);
            if (desk_win_title_hit(w, x - r.x, y - r.y)) {
                title_press(w, x, y);
                return;
            }
        }
        s_press = l;
        if (owner_at(l, x, y) != NULL) {
            s_press_owner = true;
            to_owner(l, x, y, buttons);
            return;
        }
        feed(l, x, y, true);
        return;
    }
    if (owner_at(l, x, y) != NULL) {
        feed(l, -1, -1, false);
        to_owner(l, x, y, buttons);
        return;
    }
    feed(l, x, y, false);
    desk_win_t        *hw = desk_win_of_layer(l);
    const espix_rect_t hr = comp_layer_rect(l);
    desk_win_hover(hw, x - hr.x, y - hr.y);
}

static void key(uint32_t keysym, bool down)
{
    if (down && keysym == 0xFF1B && shell_menu_open()) {
        shell_menu_show(false);
        return;
    }
    desk_win_t *w = desk_win_focused();

    if (w == NULL || desk_win_raw_key(w, keysym, down)) {
        return;
    }
    espix_lv_key_feed(desk_win_display(w), espix_lv_keysym(keysym), down);
}

void input_event(const espix_input_event_t *ev)
{
    int cx, cy;

    switch (ev->kind) {
    case ESPIX_INPUT_POINTER:
        pointer(ev->x, ev->y, ev->buttons);
        break;
    case ESPIX_INPUT_MOTION:
        comp_cursor_pos(&cx, &cy);
        pointer(cx + ev->x, cy + ev->y, s_buttons);
        break;
    case ESPIX_INPUT_KEY:
        key(ev->keysym, ev->down);
        break;
    case ESPIX_INPUT_CLOSE:
    case ESPIX_INPUT_RESIZE:
    case ESPIX_INPUT_FRAME:
    case ESPIX_INPUT_FOCUS:
    case ESPIX_INPUT_LEAVE:
        break;
    }
}
