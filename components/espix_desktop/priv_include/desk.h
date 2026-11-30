/*
 * The desktop's insides, shared by its files.
 *
 *   compositor.c  layers (a surface at a place, in a band), damage, repair, moves, cursor
 *   window.c      windows: a layer, an LVGL display on its surface, chrome, focus
 *   appwin.c      apps' windows: an espix_gfx app's buffer as a window's content
 *   input.c       pointer and keys, routed to the layer under the pointer
 *   desk.c        the task, the lock, the screen owner, starting apps
 *   theme.c       colours, fonts, metrics, styles
 *   shell/        background and icons, taskbar, start menu, dialogs
 *   apps/         the apps the desktop ships with, and the registry that names them
 *
 * One task owns all of it: espix:desktop. LVGL is called from nowhere else. Other tasks
 * post work with espix_desktop_post(); the desktop lock covers what they may still touch
 * directly (an overlay's damage, a window being freed under a painter).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

#include "espix_desktop.h"
#include "espix_display.h"
#include "espix_lvgl.h"

/* ------------------------------------------------------------------ */
/* Geometry                                                            */
/* ------------------------------------------------------------------ */

espix_rect_t desk_rect_meet(espix_rect_t a, espix_rect_t b);
espix_rect_t desk_rect_union(espix_rect_t a, espix_rect_t b);
bool         desk_rect_empty(espix_rect_t r);
bool         desk_rect_overlap(espix_rect_t a, espix_rect_t b);
bool         desk_rect_inside(espix_rect_t in, espix_rect_t out);
bool         desk_rect_has(espix_rect_t r, int x, int y);
/* `r` without `hole`, as at most four rectangles. */
size_t       desk_rect_cut(espix_rect_t r, espix_rect_t hole, espix_rect_t *out);

/* ------------------------------------------------------------------ */
/* The task                                                            */
/* ------------------------------------------------------------------ */

void desk_lock(void);
void desk_unlock(void);
bool desk_on_screen(void);
bool desk_is_task(void);
/* Wake the task to composite, from another task. */
void desk_wake(void);
/* On the task: draw what has changed before taking the next message. */
void desk_yield(void);
/* fn(arg) on the task, waited for; directly when already on it. */
bool desk_run_sync(espix_desktop_fn_t fn, void *arg);

/* The canvas's size, or 0 when the display is down. */
int desk_canvas_w(void);
int desk_canvas_h(void);

/* An app from the filesystem, argv[0] its path. stop: the desktop goes for it and comes back
 * after, for a full-screen app that needs its memory; else it runs beside the desktop. */
void desk_launch(int argc, char *const argv[], bool stop);

/* ------------------------------------------------------------------ */
/* Launchers: desktop entries (launchers.c)                            */
/* ------------------------------------------------------------------ */

/* The desktop's user, as places.c has it. */
#define DESK_HOME "/home/esp"

typedef struct {
    char       id[40];          /* the file's name less .desktop */
    char       name[40];
    char       exec[160];       /* its field codes dropped */
    char       icon[24];        /* a Lucide name */
    lv_color_t colour;          /* the icon's tile */
    bool       terminal;        /* runs in the desktop's terminal */
    bool       stop;            /* X-Espix-StopDesktop */
    bool       nodisplay;
} desk_entry_t;

/* The applications the start menu lists, by name: the system's, the user's replacing theirs. */
int         entries_apps(desk_entry_t *out, int max);
/* The entries in ~/Desktop, by name. */
int         entries_desktop(desk_entry_t *out, int max);
/* Fingerprints of the two lists' directories: a change means reading them again. */
uint32_t    entries_apps_stamp(void);
uint32_t    entries_desktop_stamp(void);
/* Is its program there to run? */
bool        entry_installed(const desk_entry_t *e);
void        entry_launch(const desk_entry_t *e);
/* Its icon at a tile's size (large) or a menu's; a name without one is app-window. */
const char *entry_glyph(const desk_entry_t *e, bool large);
/* A .desktop file opened from Files or `desktop open`: started. */
void        entry_open_file(const char *path);

/* Apps' windows (appwin.c): offered to espix_gfx while the desktop runs, and their commits
 * taken each turn, before composing. */
void appwin_start(void);
void appwin_stop(void);
void appwin_turn(void);
void appwin_flushed(void);

/* ------------------------------------------------------------------ */
/* Compositor                                                          */
/* ------------------------------------------------------------------ */

/* Bands stack in this order whatever the order of raising; a layer raises within its band. */
typedef enum {
    DESK_BAND_BACK = 0,
    DESK_BAND_WIN,
    DESK_BAND_PANEL,
    DESK_BAND_POPUP,
} desk_band_t;

typedef struct desk_layer desk_layer_t;

/* A moving picture over part of a layer: draw what is inside `clip` (canvas) at (x, y). */
typedef void (*desk_overlay_fn)(void *ctx, espix_canvas_t *c, int x, int y, espix_rect_t clip);
/* The picture as its own JPEG, exactly the overlay's size: copy it to `out`, or return 0. */
typedef size_t (*desk_overlay_jpeg_fn)(void *ctx, uint8_t *out, size_t cap);

desk_layer_t *comp_layer_new(desk_band_t band, int x, int y, espix_surface_t *s, void *owner);
void          comp_layer_free(desk_layer_t *l);
void         *comp_layer_owner(const desk_layer_t *l);
desk_band_t   comp_layer_band(const desk_layer_t *l);
espix_rect_t  comp_layer_rect(const desk_layer_t *l);
espix_surface_t *comp_layer_surface(desk_layer_t *l);
bool          comp_layer_hidden(const desk_layer_t *l);

/* A new surface (a resize), at a new place. */
void comp_layer_set_surface(desk_layer_t *l, espix_surface_t *s, int x, int y);
/* Bigger than its surface: what neither the surface nor the overlay covers is the rim colour. */
void comp_layer_set_extent(desk_layer_t *l, int w, int h);
void comp_layer_set_rim(desk_layer_t *l, espix_px_t rim);
void comp_layer_move(desk_layer_t *l, int x, int y);
void comp_layer_show(desk_layer_t *l, bool on);
/* To the top of its band; true when the order changed. */
bool comp_layer_raise(desk_layer_t *l);
/* The top visible layer of a band, or NULL. */
desk_layer_t *comp_layer_top(desk_band_t band);
/* The top visible layer at a canvas point, or NULL. */
desk_layer_t *comp_layer_at(int x, int y);
/* The same, or a window within `margin` of the point that nothing above it covers there. */
desk_layer_t *comp_layer_near(int x, int y, int margin);

/* These pixels of the layer changed (layer coordinates). Any task, under the desktop lock. */
void comp_layer_damage(desk_layer_t *l, espix_rect_t r);
/* These pixels of the canvas need putting back. */
void comp_damage(espix_rect_t r);
/* The owner moved pixels in its surface by dy rows, into `r` (layer coordinates). */
void comp_layer_scrolled(desk_layer_t *l, espix_rect_t r, int dy);

void comp_layer_set_overlay(desk_layer_t *l, espix_rect_t r, desk_overlay_fn fn,
                            desk_overlay_jpeg_fn jpeg, void *ctx);
/* Part of the layer drawn over its overlay (controls); empty for none. */
void comp_layer_set_overlay_over(desk_layer_t *l, espix_rect_t r);

/* A drag: moves inside it are coalesced and sent to a viewer as copies. */
void comp_drag_begin(desk_layer_t *l);
void comp_drag_end(void);
/* Applies a drag motion still owed once its tick is up; the ms until it is, or UINT32_MAX. */
uint32_t comp_drag_tick(void);

/* Put the pending damage on the canvas, in one hold of it. */
void comp_flush(void);
bool comp_pending(void);
/* Everything, from the layers. */
void comp_repaint(void);
/* The canvas changed size: every layer stays, the screen is rebuilt. */
void comp_resized(void);
/* Forget every layer and the cursor: the desktop is going. */
void comp_reset(void);

/* An outline of a window's new bounds while its edge is dragged; empty for none. */
void comp_outline(espix_rect_t r);

typedef enum {
    DESK_CUR_ARROW = 0,
    DESK_CUR_EW,        /* a left or right edge */
    DESK_CUR_NS,        /* the top or bottom */
    DESK_CUR_NWSE,      /* the top-left or bottom-right corner */
    DESK_CUR_NESW,      /* the top-right or bottom-left */
    DESK_CUR_N,
} desk_cursor_t;

void comp_cursor_shape(desk_cursor_t shape);
void comp_cursor_move(int x, int y);
void comp_cursor_pos(int *x, int *y);
void comp_cursor_conceal(void);

/* ------------------------------------------------------------------ */
/* Theme                                                               */
/* ------------------------------------------------------------------ */

#define DESK_TITLE_H    26
#define DESK_PANEL_H    32
#define DESK_BORDER     1

typedef struct {
    lv_color_t desktop;     /* behind everything */
    lv_color_t win_bg;      /* a window's content */
    lv_color_t edge;        /* window border */
    lv_color_t title;       /* an unfocused title bar */
    lv_color_t title_focus; /* the focused one, and selection everywhere */
    lv_color_t text;
    lv_color_t text_dim;
    lv_color_t panel;       /* taskbar and menus */
    lv_color_t hover;
    lv_color_t accent;      /* the start button's mark */
    lv_color_t danger;      /* close, power off */
} desk_palette_t;

extern const desk_palette_t desk_pal;

void        theme_init(void);
void        theme_stop(void);
/* A display themed as the desktop: the default theme, espix's palette and fonts. */
void        theme_apply(lv_display_t *d);
/* Styles shared across the shell and the apps. */
lv_style_t *theme_style_panel(void);    /* a plain flat container */
lv_style_t *theme_style_item(void);     /* a row in a list or menu */
lv_style_t *theme_style_scrollbar(void);
/* The item style with hover, keyboard focus and checked lit. */
void        theme_item(lv_obj_t *o);
/* A label in an icon font. */
lv_obj_t   *theme_icon(lv_obj_t *parent, const char *icon, int size);

/* ------------------------------------------------------------------ */
/* Windows                                                             */
/* ------------------------------------------------------------------ */

typedef struct desk_win desk_win_t;

typedef struct {
    /* A key while focused; true when taken, else it goes to LVGL's focus group. */
    bool (*key)(desk_win_t *w, uint32_t keysym, bool down, void *ctx);
    /* The window is going: let go of it. Its LVGL objects are deleted after this. */
    void (*close)(desk_win_t *w, void *ctx);
    /* The content area is about to be cw x ch: false refuses, and the window stays as it is. */
    bool (*resizing)(desk_win_t *w, int cw, int ch, void *ctx);
    /* The content area changed size. */
    void (*resized)(desk_win_t *w, void *ctx);
    /* It gained or lost the keyboard. */
    void (*focus)(desk_win_t *w, bool on, void *ctx);
    /* The pointer moved over it (window coordinates), or left it (x = y = -1). */
    void (*hover)(desk_win_t *w, int x, int y, void *ctx);
    /* The close button: true when the owner will close the window itself. */
    bool (*close_request)(desk_win_t *w, void *ctx);
    /* The pointer over the content, or holding a press that began there (content coordinates,
     * RFB's buttons and wheel). Set, it takes the content's pointer from LVGL. */
    void (*pointer)(desk_win_t *w, int x, int y, uint8_t buttons, void *ctx);
    /* The pointer left the content that `pointer` was getting. */
    void (*leave)(desk_win_t *w, void *ctx);
} desk_win_ops_t;

/* A window whose content area is cw x ch, placed by the desktop. */
desk_win_t *desk_win_new(const char *title, int cw, int ch, const desk_win_ops_t *ops, void *ctx);
/* The same, its content all overlay: its surface holds only the title bar. */
desk_win_t *desk_win_new_frame(const char *title, int cw, int ch, const desk_win_ops_t *ops, void *ctx);
void        desk_win_close(desk_win_t *w);
void        desk_win_set_title(desk_win_t *w, const char *title);
const char *desk_win_title(const desk_win_t *w);

lv_obj_t     *desk_win_content(desk_win_t *w);
lv_display_t *desk_win_display(desk_win_t *w);
lv_group_t   *desk_win_group(desk_win_t *w);
desk_layer_t *desk_win_layer(desk_win_t *w);
/* The content area in window coordinates. */
espix_rect_t  desk_win_content_rect(desk_win_t *w);
espix_rect_t  desk_win_rect(const desk_win_t *w);

/* Bring it forward, unhiding it: what opening an app's window again means. */
void desk_win_present(desk_win_t *w);
void desk_win_focus(desk_win_t *w);
void desk_win_minimize(desk_win_t *w);
void desk_win_toggle_max(desk_win_t *w);
void desk_win_set_fullscreen(desk_win_t *w, bool on);
/* Its size is the owner's: no maximise, no edges to drag. */
void desk_win_set_fixed(desk_win_t *w);

/* Edges a press at canvas point (x, y) would drag: DESK_EDGE_* bits, 0 for none. The zone
 * reaches DESK_EDGE_OUT pixels outside the window, where comp_layer_near() finds it. */
#define DESK_EDGE_L   0x1
#define DESK_EDGE_R   0x2
#define DESK_EDGE_T   0x4
#define DESK_EDGE_B   0x8
#define DESK_EDGE_OUT 4
int  desk_win_edges_at(desk_win_t *w, int x, int y);
void desk_win_min_size(const desk_win_t *w, int *mw, int *mh);
void desk_win_max_size(const desk_win_t *w, int *mw, int *mh);
/* The owner's limits on the content, 0 for none; a window outside them is resized into them. */
void desk_win_set_limits(desk_win_t *w, int min_cw, int min_ch, int max_cw, int max_ch);
bool desk_win_fullscreen(const desk_win_t *w);
bool desk_win_hidden(const desk_win_t *w);
bool desk_win_maxed(const desk_win_t *w);
/* Resize to an outer size, at a place. */
bool desk_win_resize(desk_win_t *w, int x, int y, int width, int height);

/* A moving picture at `r` (content coordinates); see desk_overlay_fn. */
void desk_win_set_overlay(desk_win_t *w, espix_rect_t r, desk_overlay_fn fn,
                          desk_overlay_jpeg_fn jpeg, void *ctx);
void desk_win_set_overlay_over(desk_win_t *w, espix_rect_t r);
/* Pixels of the window changed outside LVGL (an overlay): any task. */
void desk_win_damage(desk_win_t *w, espix_rect_t r);
/* Move the pixels in `r` (window coordinates) by dy rows, as LVGL would draw them: a scroll. */
void desk_win_scroll(desk_win_t *w, espix_rect_t r, int dy);

desk_win_t *desk_win_focused(void);
desk_win_t *desk_win_of_layer(desk_layer_t *l);
/* In creation order, for the taskbar. */
desk_win_t *desk_win_first(void);
desk_win_t *desk_win_next(desk_win_t *w);
int         desk_win_count(void);
/* Is the press at window point (x, y) on the title bar's empty part? */
bool        desk_win_title_hit(desk_win_t *w, int x, int y);
bool        desk_win_raw_key(desk_win_t *w, uint32_t keysym, bool down);
/* Does the owner take the pointer at window point (x, y)? */
bool        desk_win_takes_pointer(desk_win_t *w, int x, int y);
/* The pointer for the owner, at window point (x, y). */
void        desk_win_pointer(desk_win_t *w, int x, int y, uint8_t buttons);
void        desk_win_leave(desk_win_t *w);
void        desk_win_hover(desk_win_t *w, int x, int y);
void        desk_win_close_all(void);
/* The canvas changed size: windows follow it or stay reachable. */
void        desk_win_canvas_resized(void);

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

void input_event(const espix_input_event_t *ev);
void input_reset(void);
/* A layer is going: forget any press or hover it held. */
void input_forget(desk_layer_t *l);

/* ------------------------------------------------------------------ */
/* Shell                                                               */
/* ------------------------------------------------------------------ */

bool  shell_start(void);
void  shell_stop(void);
void  shell_resized(void);
/* Windows came, went, or changed focus or state: the taskbar follows. */
void  shell_windows_changed(void);
/* Every few seconds: the clock, the icons, the volumes. */
void  shell_tick(void);
bool  shell_menu_open(void);
void  shell_menu_show(bool on);
/* Is l the start menu, or the menu flown out of it? */
bool          shell_menu_has(const desk_layer_t *l);
desk_layer_t *shell_panel_layer(void);
/* The panel goes while a fullscreen window is on top. */
void  shell_panel_show(bool on);
int   shell_work_h(void);
/* Ask before a reboot or a power-off. */
void  shell_confirm(bool poweroff);
/* A starting app's progress, in a window of its own; permille < 0 for none to show. */
void  shell_progress(const char *line1, const char *line2, int permille);

/* A layer of the shell's own, drawn by an LVGL display: the background, the taskbar, a menu. */
typedef struct {
    espix_surface_t *surf;
    lv_display_t    *disp;
    desk_layer_t    *layer;
    bool             mapped;
    bool             visible;
} shell_layer_t;

bool shell_layer_init(shell_layer_t *s, desk_band_t band, int x, int y, int w, int h);
void shell_layer_free(shell_layer_t *s);
void shell_layer_show(shell_layer_t *s, bool on);
/* A new size and place: a new surface, drawn before it is shown. */
bool shell_layer_resize(shell_layer_t *s, int x, int y, int w, int h);
lv_obj_t *shell_layer_screen(shell_layer_t *s);
/* Where an object is on the canvas. */
espix_rect_t shell_obj_rect(shell_layer_t *s, lv_obj_t *o);

/* The parts of the shell, each in its own file. */
bool  background_start(void);
void  background_stop(void);
void  background_resized(void);
void  background_tick(void);
void  background_deselect(void);
size_t background_describe(char *out, size_t len);
bool  panel_start(void);
void  panel_stop(void);
void  panel_resized(void);
void  panel_tick(void);
size_t panel_describe(char *out, size_t len);
void  panel_menu_shown(bool on);
bool  menu_start(void);
void  menu_stop(void);
void  menu_resized(void);
size_t menu_describe(char *out, size_t len);
void  dialog_stop(void);
/* For `desktop ls`: the shell's own targets. */
size_t shell_describe(char *out, size_t len);

/* ------------------------------------------------------------------ */
/* Apps                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;               /* what `desktop open <name>` takes */
    const char *label;              /* what the menu says */
    const char *icon;               /* ESPIX_ICON_* */
    bool        in_menu;
    const char *const *exts;        /* extensions it opens, NULL-terminated, or NULL */
    void (*open)(const char *path); /* NULL path: the app's own start */
} desk_app_t;

const desk_app_t *apps_all(size_t *n);
const desk_app_t *apps_find(const char *name);
/* Open a file in whatever handles its extension; false when nothing does. */
bool  apps_open_file(const char *path);

void  terminal_open(const char *cmd);
void  files_open(const char *path);
void  photo_open(const char *path);
void  music_open(const char *path);
void  video_open(const char *path);
void  settings_open(const char *path);
void  about_open(const char *path);
