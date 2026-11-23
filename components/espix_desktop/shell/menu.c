/*
 * The start menu: the desktop's own apps, then Applications -- the programs installed as
 * desktop entries (launchers.c), in a menu that flies out to the right when it is pointed at --
 * then the two that end the session, where every desktop keeps them, so a slip on "about" is
 * not a slip on "power off". The entries are read again when the menu opens, if their
 * directories changed.
 */

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "espix_icons.h"

#include "desk.h"

#define MENU_W    210
#define SUB_W     220
#define ROW_H     32
#define DIVIDER_H 9
#define PAD       5
#define APPS_MAX  24

typedef struct {
    const char *name;       /* an app's registry name, an action, or "apps" */
    const char *label;
    const char *icon;
} item_t;

static const item_t s_items[] = {
    { "files",    "Files",        ESPIX_ICON_FOLDER },
    { "terminal", "Terminal",     ESPIX_ICON_TERMINAL },
    { "settings", "Settings",     ESPIX_ICON_SETTINGS },
    { "about",    "About",        ESPIX_ICON_INFO },
    { NULL,       NULL,           NULL },
    { "apps",     "Applications", ESPIX_ICON_APP_WINDOW },
    { NULL,       NULL,           NULL },
    { "reboot",   "Restart",      ESPIX_ICON_ROTATE_CCW },
    { "poweroff", "Power off",    ESPIX_ICON_POWER },
};
#define ITEM_N ((int)(sizeof(s_items) / sizeof(s_items[0])))
#define APPS_ITEM 5             /* Applications, and the divider after it, show only with entries */

static shell_layer_t s_menu;
static shell_layer_t s_sub;             /* Applications, beside the menu */
static lv_obj_t     *s_row[ITEM_N];
static lv_obj_t     *s_app_row[APPS_MAX];
static desk_entry_t *s_apps;            /* APPS_MAX of them, in PSRAM */
static int           s_napps;
static uint32_t      s_apps_stamp;
static bool          s_open;
static bool          s_sub_open;

static bool item_shown(int i)
{
    return s_napps > 0 || (i != APPS_ITEM && i != APPS_ITEM + 1);
}

/* The rows, the dividers, the padding and the border: the layout LVGL will make. */
static int menu_h(void)
{
    int h = 2 * PAD + 2;

    for (int i = 0; i < ITEM_N; i++) {
        if (item_shown(i)) {
            h += (s_items[i].name == NULL) ? DIVIDER_H : ROW_H;
        }
    }
    return h;
}

static int sub_h(void)
{
    return 2 * PAD + 2 + (s_napps > 0 ? s_napps : 1) * ROW_H;
}

static int menu_y(void)
{
    return desk_canvas_h() - DESK_PANEL_H - menu_h();
}

/* Level with the Applications row, and kept above the taskbar. */
static int sub_y(void)
{
    int y = (s_row[APPS_ITEM] != NULL) ? shell_obj_rect(&s_menu, s_row[APPS_ITEM]).y - PAD - 1 : menu_y();

    if (y + sub_h() > desk_canvas_h() - DESK_PANEL_H) {
        y = desk_canvas_h() - DESK_PANEL_H - sub_h();
    }
    return (y < 0) ? 0 : y;
}

static void sub_show(bool on)
{
    if (s_sub.layer == NULL || s_sub_open == on) {
        return;
    }
    s_sub_open = on;
    if (on) {
        (void)shell_layer_resize(&s_sub, 2 + MENU_W - 1, sub_y(), SUB_W, sub_h());
        comp_layer_raise(s_sub.layer);
    }
    if (s_row[APPS_ITEM] != NULL) {
        if (on) {
            lv_obj_add_state(s_row[APPS_ITEM], LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_row[APPS_ITEM], LV_STATE_CHECKED);
        }
    }
    shell_layer_show(&s_sub, on);
}

static void app_clicked(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);

    shell_menu_show(false);
    if (i < s_napps) {
        entry_launch(&s_apps[i]);
    }
}

static void item_clicked(lv_event_t *e)
{
    const item_t *it = lv_event_get_user_data(e);

    if (strcmp(it->name, "apps") == 0) {
        sub_show(true);
        return;
    }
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

/* Pointing at a row opens Applications if it is that one, and closes it if not. */
static void item_hovered(lv_event_t *e)
{
    const item_t *it = lv_event_get_user_data(e);

    sub_show(strcmp(it->name, "apps") == 0);
}

static void panel_style(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, desk_pal.panel, 0);
    lv_obj_set_style_border_width(scr, 1, 0);
    lv_obj_set_style_border_color(scr, desk_pal.edge, 0);
    lv_obj_set_style_pad_all(scr, PAD, 0);
    lv_obj_set_style_pad_row(scr, 0, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
}

static void divider(lv_obj_t *scr)
{
    lv_obj_t *d = lv_obj_create(scr);

    lv_obj_remove_style_all(d);
    lv_obj_set_size(d, LV_PCT(100), DIVIDER_H);
    lv_obj_set_style_border_side(d, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(d, 1, 0);
    lv_obj_set_style_border_color(d, desk_pal.edge, 0);
}

static lv_obj_t *row(lv_obj_t *scr, const char *icon, const char *label, lv_event_cb_t cb, void *arg)
{
    lv_obj_t *r = lv_obj_create(scr);

    lv_obj_remove_style_all(r);
    theme_item(r);
    lv_obj_set_size(r, LV_PCT(100), ROW_H);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, 10, 0);
    lv_obj_set_clickable(r, true);
    lv_obj_set_scrollable(r, false);
    if (cb != NULL) {
        lv_obj_add_event_cb(r, cb, LV_EVENT_CLICKED, arg);
    }

    theme_icon(r, icon, 16);
    lv_obj_t *l = lv_label_create(r);
    lv_label_set_text(l, label);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(l, 1);
    return r;
}

static void menu_build(void)
{
    lv_obj_t *scr = shell_layer_screen(&s_menu);

    lv_obj_clean(scr);
    memset(s_row, 0, sizeof(s_row));
    for (int i = 0; i < ITEM_N; i++) {
        if (!item_shown(i)) {
            continue;
        }
        if (s_items[i].name == NULL) {
            divider(scr);
            continue;
        }
        s_row[i] = row(scr, s_items[i].icon, s_items[i].label, item_clicked, (void *)&s_items[i]);
        lv_obj_add_event_cb(s_row[i], item_hovered, LV_EVENT_HOVER_OVER, (void *)&s_items[i]);
        if (i == APPS_ITEM) {
            theme_icon(s_row[i], ESPIX_ICON_CHEVRON_RIGHT, 16);
        }
    }
}

static void sub_build(void)
{
    lv_obj_t *scr = shell_layer_screen(&s_sub);

    lv_obj_clean(scr);
    memset(s_app_row, 0, sizeof(s_app_row));
    for (int k = 0; k < s_napps; k++) {
        s_app_row[k] = row(scr, entry_glyph(&s_apps[k], false), s_apps[k].name, app_clicked,
                           (void *)(intptr_t)k);
    }
}

/* The entries as they are now, and both menus built and sized for them. */
static void menu_refresh(void)
{
    s_apps_stamp = entries_apps_stamp();
    s_napps      = (s_apps != NULL) ? entries_apps(s_apps, APPS_MAX) : 0;
    (void)shell_layer_resize(&s_menu, 2, menu_y(), MENU_W, menu_h());
    menu_build();
    (void)shell_layer_resize(&s_sub, 2 + MENU_W - 1, sub_y(), SUB_W, sub_h());
    sub_build();
}

bool menu_start(void)
{
    if (s_apps == NULL) {
        s_apps = heap_caps_calloc(APPS_MAX, sizeof(*s_apps), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_apps_stamp = entries_apps_stamp();
    s_napps      = (s_apps != NULL) ? entries_apps(s_apps, APPS_MAX) : 0;

    if (!shell_layer_init(&s_menu, DESK_BAND_POPUP, 2, menu_y(), MENU_W, menu_h())) {
        return false;
    }
    if (!shell_layer_init(&s_sub, DESK_BAND_POPUP, 2 + MENU_W - 1, menu_y(), SUB_W, sub_h())) {
        shell_layer_free(&s_menu);
        return false;
    }
    panel_style(shell_layer_screen(&s_menu));
    panel_style(shell_layer_screen(&s_sub));
    menu_build();
    sub_build();
    shell_layer_show(&s_menu, false);
    shell_layer_show(&s_sub, false);
    s_open     = false;
    s_sub_open = false;
    return true;
}

void menu_stop(void)
{
    shell_layer_free(&s_sub);
    shell_layer_free(&s_menu);
    memset(s_row, 0, sizeof(s_row));
    memset(s_app_row, 0, sizeof(s_app_row));
    heap_caps_free(s_apps);
    s_apps     = NULL;
    s_napps    = 0;
    s_open     = false;
    s_sub_open = false;
}

void menu_resized(void)
{
    (void)shell_layer_resize(&s_menu, 2, menu_y(), MENU_W, menu_h());
    (void)shell_layer_resize(&s_sub, 2 + MENU_W - 1, sub_y(), SUB_W, sub_h());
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
    if (on && entries_apps_stamp() != s_apps_stamp) {
        menu_refresh();
    }
    if (!on) {
        sub_show(false);
    }
    s_open = on;
    if (on) {
        comp_layer_raise(s_menu.layer);
    }
    shell_layer_show(&s_menu, on);
    panel_menu_shown(on);
}

bool shell_menu_has(const desk_layer_t *l)
{
    return l != NULL && (l == s_menu.layer || l == s_sub.layer);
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
    for (int i = 0; s_sub_open && i < s_napps && n < len; i++) {
        const espix_rect_t r = shell_obj_rect(&s_sub, s_app_row[i]);
        n += (size_t)snprintf(out + n, len - n, "menu %s %d,%d %dx%d\n", s_apps[i].id, r.x, r.y, r.w, r.h);
    }
    return (n < len) ? n : len;
}
