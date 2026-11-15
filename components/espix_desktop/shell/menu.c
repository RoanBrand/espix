/*
 * The start menu: the desktop's own apps, a divider, then the two that end the session --
 * where every desktop keeps them, so a slip on "about" is not a slip on "power off".
 */

#include <stdio.h>
#include <string.h>

#include "espix_icons.h"

#include "desk.h"

#define MENU_W    210
#define ROW_H     32
#define DIVIDER_H 9
#define PAD       5

typedef struct {
    const char *name;       /* an app's registry name, or an action */
    const char *label;
    const char *icon;
} item_t;

static const item_t s_items[] = {
    { "files",    "Files",     ESPIX_ICON_FOLDER },
    { "terminal", "Terminal",  ESPIX_ICON_TERMINAL },
    { "settings", "Settings",  ESPIX_ICON_SETTINGS },
    { "about",    "About",     ESPIX_ICON_INFO },
    { NULL,       NULL,        NULL },
    { "reboot",   "Restart",   ESPIX_ICON_ROTATE_CCW },
    { "poweroff", "Power off", ESPIX_ICON_POWER },
};
#define ITEM_N ((int)(sizeof(s_items) / sizeof(s_items[0])))

static shell_layer_t s_menu;
static lv_obj_t     *s_row[ITEM_N];
static bool          s_open;

/* The rows, the divider, the padding and the border: the layout LVGL will make. */
static int menu_h(void)
{
    int h = 2 * PAD + 2;

    for (int i = 0; i < ITEM_N; i++) {
        h += (s_items[i].name == NULL) ? DIVIDER_H : ROW_H;
    }
    return h;
}

static void item_clicked(lv_event_t *e)
{
    const item_t *it = lv_event_get_user_data(e);

    shell_menu_show(false);
    if (strcmp(it->name, "reboot") == 0) {
        shell_confirm(false);
    } else if (strcmp(it->name, "poweroff") == 0) {
        shell_confirm(true);
    } else {
        const desk_app_t *app = apps_find(it->name);
        if (app != NULL) {
            app->open(NULL);
        }
    }
}

bool menu_start(void)
{
    const int h = menu_h();

    if (!shell_layer_init(&s_menu, DESK_BAND_POPUP, 2, desk_canvas_h() - DESK_PANEL_H - h,
                          MENU_W, h)) {
        return false;
    }
    lv_obj_t *scr = shell_layer_screen(&s_menu);

    lv_obj_set_style_bg_color(scr, desk_pal.panel, 0);
    lv_obj_set_style_border_width(scr, 1, 0);
    lv_obj_set_style_border_color(scr, desk_pal.edge, 0);
    lv_obj_set_style_pad_all(scr, PAD, 0);
    lv_obj_set_style_pad_row(scr, 0, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);

    for (int i = 0; i < ITEM_N; i++) {
        if (s_items[i].name == NULL) {
            lv_obj_t *d = lv_obj_create(scr);
            lv_obj_remove_style_all(d);
            lv_obj_set_size(d, LV_PCT(100), DIVIDER_H);
            lv_obj_set_style_border_side(d, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(d, 1, 0);
            lv_obj_set_style_border_color(d, desk_pal.edge, 0);
            s_row[i] = NULL;
            continue;
        }
        lv_obj_t *r = lv_obj_create(scr);
        lv_obj_remove_style_all(r);
        theme_item(r);
        lv_obj_set_size(r, LV_PCT(100), ROW_H);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(r, 10, 0);
        lv_obj_set_clickable(r, true);
        lv_obj_set_scrollable(r, false);
        lv_obj_add_event_cb(r, item_clicked, LV_EVENT_CLICKED, (void *)&s_items[i]);

        theme_icon(r, s_items[i].icon, 16);
        lv_obj_t *l = lv_label_create(r);
        lv_label_set_text_static(l, s_items[i].label);
        s_row[i] = r;
    }
    shell_layer_show(&s_menu, false);
    s_open = false;
    return true;
}

void menu_stop(void)
{
    shell_layer_free(&s_menu);
    memset(s_row, 0, sizeof(s_row));
    s_open = false;
}

void menu_resized(void)
{
    (void)shell_layer_resize(&s_menu, 2, desk_canvas_h() - DESK_PANEL_H - menu_h(), MENU_W, menu_h());
}

bool shell_menu_open(void)
{
    return s_open;
}

void shell_menu_show(bool on)
{
    if (s_menu.layer == NULL || s_open == on) {
        return;
    }
    s_open = on;
    if (on) {
        comp_layer_raise(s_menu.layer);
    }
    shell_layer_show(&s_menu, on);
    panel_menu_shown(on);
}

desk_layer_t *shell_menu_layer(void)
{
    return s_menu.layer;
}

size_t menu_describe(char *out, size_t len)
{
    size_t n = 0;

    if (!s_open) {
        return 0;
    }
    for (int i = 0; i < ITEM_N && n < len; i++) {
        if (s_row[i] != NULL) {
            const espix_rect_t r = shell_obj_rect(&s_menu, s_row[i]);
            n += (size_t)snprintf(out + n, len - n, "menu %s %d,%d %dx%d\n", s_items[i].name,
                                  r.x, r.y, r.w, r.h);
        }
    }
    return (n < len) ? n : len;
}
