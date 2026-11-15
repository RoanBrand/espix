/*
 * The icons down the desktop's left edge -- the programs on the filesystem it offers, then the
 * volumes mounted for the user. A click selects, a double click opens; a program that is not
 * installed shows greyed. The rest of the background is the compositor's plain colour, so only
 * this column is a surface.
 */

#include <stdio.h>
#include <string.h>

#include "espix_fonts.h"
#include "espix_icons.h"
#include "espix_places.h"

#include "desk.h"

#define CELL_W  84
#define CELL_H  84
#define PLATE   52
#define LEFT    12
#define TOP     12
#define GAP     6
#define COL_W   (CELL_W + 2 * LEFT)

typedef struct {
    const char *label;
    const char *path;
    const char *icon;
    lv_color_t  colour;
} launcher_t;

static const launcher_t s_launchers[] = {
    { "plasma", "/bin/plasma", ESPIX_ICON_SPARKLES,  LV_COLOR_MAKE(0x8E, 0x44, 0xAD) },
    { "doom",   "/bin/doom",   ESPIX_ICON_GAMEPAD_2, LV_COLOR_MAKE(0xC0, 0x39, 0x2B) },
};
#define LAUNCHER_N ((int)(sizeof(s_launchers) / sizeof(s_launchers[0])))

static shell_layer_t s_bg;
static lv_obj_t     *s_column;
static lv_obj_t     *s_icon[LAUNCHER_N];
static bool          s_avail[LAUNCHER_N];
static espix_place_t s_vols[ESPIX_PLACES_MAX];
static lv_obj_t     *s_vol_icon[ESPIX_PLACES_MAX];
static int           s_nvols;

/* fopen, not access(): LittleFS never implemented access(). */
static bool installed(const char *path)
{
    FILE *f = fopen(path, "rb");

    if (f == NULL) {
        return false;
    }
    fclose(f);
    return true;
}

static void select_only(lv_obj_t *o)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_column); i++) {
        lv_obj_t *c = lv_obj_get_child(s_column, (int32_t)i);
        if (c != o) {
            lv_obj_remove_state(c, LV_STATE_CHECKED);
        }
    }
    if (o != NULL) {
        lv_obj_add_state(o, LV_STATE_CHECKED);
    }
}

static void icon_event(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_current_target_obj(e);
    const int i = (int)(intptr_t)lv_event_get_user_data(e);

    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        select_only(o);
        return;
    }
    select_only(NULL);
    if (i >= 0) {
        s_avail[i] = installed(s_launchers[i].path);
        if (s_avail[i]) {
            desk_launch(s_launchers[i].path);
        } else {
            lv_obj_add_state(o, LV_STATE_DISABLED);
        }
    } else if (-i - 1 < s_nvols) {
        files_open(s_vols[-i - 1].path);
    }
}

static lv_obj_t *icon_new(const char *label, const char *icon, lv_color_t colour, int id)
{
    lv_obj_t *cell = lv_obj_create(s_column);

    lv_obj_remove_style_all(cell);
    lv_obj_set_size(cell, CELL_W, CELL_H);
    lv_obj_set_style_radius(cell, 8, 0);
    lv_obj_set_style_bg_color(cell, desk_pal.hover, LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_opa(cell, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cell, 4, 0);
    lv_obj_set_clickable(cell, true);
    lv_obj_set_scrollable(cell, false);

    lv_obj_t *plate = lv_obj_create(cell);
    lv_obj_remove_style_all(plate);
    lv_obj_set_size(plate, PLATE, PLATE);
    lv_obj_set_style_radius(plate, 12, 0);
    lv_obj_set_style_bg_opa(plate, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(plate, colour, 0);
    lv_obj_set_clickable(plate, false);

    lv_obj_t *glyph = theme_icon(plate, icon, 48);
    lv_obj_set_style_text_color(glyph, lv_color_white(), 0);
    lv_obj_set_style_transform_scale(glyph, 200, 0);
    lv_obj_center(glyph);

    lv_obj_t *text = lv_label_create(cell);
    lv_label_set_text(text, label);
    lv_obj_set_style_text_color(text, desk_pal.text, 0);
    lv_obj_set_style_text_font(text, &espix_font_ui_12, 0);

    lv_obj_add_event_cb(cell, icon_event, LV_EVENT_PRESSED, (void *)(intptr_t)id);
    lv_obj_add_event_cb(cell, icon_event, LV_EVENT_DOUBLE_CLICKED, (void *)(intptr_t)id);
    return cell;
}

static void bg_pressed(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) == lv_event_get_current_target_obj(e)) {
        select_only(NULL);
    }
}

static void vols_build(void)
{
    for (int i = 0; i < s_nvols; i++) {
        if (s_vol_icon[i] != NULL) {
            lv_obj_delete(s_vol_icon[i]);
            s_vol_icon[i] = NULL;
        }
    }
    static espix_place_t all[ESPIX_PLACES_MAX];
    const size_t         n = espix_places(all, ESPIX_PLACES_MAX);

    s_nvols = 0;
    for (size_t i = 0; i < n; i++) {
        if (all[i].volume) {
            s_vols[s_nvols] = all[i];
            s_vol_icon[s_nvols] = icon_new(all[i].label, ESPIX_ICON_HARD_DRIVE,
                                           lv_color_hex(0x16A085), -s_nvols - 1);
            s_nvols++;
        }
    }
}

/* A volume came or went: the icons follow, without a reboot. */
static void vols_refresh(void)
{
    static espix_place_t all[ESPIX_PLACES_MAX];
    const size_t         n = espix_places(all, ESPIX_PLACES_MAX);
    int                  k = 0;
    bool                 same = true;

    for (size_t i = 0; i < n; i++) {
        if (all[i].volume) {
            same = same && k < s_nvols && strcmp(all[i].path, s_vols[k].path) == 0;
            k++;
        }
    }
    if (!same || k != s_nvols) {
        vols_build();
    }
}

void background_deselect(void)
{
    if (s_column != NULL) {
        select_only(NULL);
    }
}

bool background_start(void)
{
    if (!shell_layer_init(&s_bg, DESK_BAND_BACK, 0, 0, COL_W, shell_work_h())) {
        return false;
    }
    lv_obj_t *scr = shell_layer_screen(&s_bg);

    lv_obj_set_style_bg_color(scr, desk_pal.desktop, 0);
    lv_obj_add_event_cb(scr, bg_pressed, LV_EVENT_PRESSED, NULL);

    s_column = lv_obj_create(scr);
    lv_obj_remove_style_all(s_column);
    lv_obj_set_pos(s_column, LEFT, TOP);
    lv_obj_set_size(s_column, CELL_W, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_column, GAP, 0);
    lv_obj_set_scrollable(s_column, false);
    lv_obj_set_clickable(s_column, false);

    for (int i = 0; i < LAUNCHER_N; i++) {
        s_avail[i] = installed(s_launchers[i].path);
        s_icon[i]  = icon_new(s_launchers[i].label, s_launchers[i].icon, s_launchers[i].colour, i);
        if (!s_avail[i]) {
            lv_obj_add_state(s_icon[i], LV_STATE_DISABLED);
        }
    }
    s_nvols = 0;
    vols_build();
    return true;
}

void background_stop(void)
{
    shell_layer_free(&s_bg);
    s_column = NULL;
    s_nvols  = 0;
    memset(s_icon, 0, sizeof(s_icon));
    memset(s_vol_icon, 0, sizeof(s_vol_icon));
}

void background_resized(void)
{
    (void)shell_layer_resize(&s_bg, 0, 0, COL_W, shell_work_h());
}

void background_tick(void)
{
    for (int i = 0; i < LAUNCHER_N; i++) {
        const bool now = installed(s_launchers[i].path);

        if (now != s_avail[i]) {
            s_avail[i] = now;
            if (now) {
                lv_obj_remove_state(s_icon[i], LV_STATE_DISABLED);
            } else {
                lv_obj_add_state(s_icon[i], LV_STATE_DISABLED);
            }
        }
    }
    vols_refresh();
}

size_t background_describe(char *out, size_t len)
{
    size_t n = 0;

    for (int i = 0; i < LAUNCHER_N && n < len; i++) {
        const espix_rect_t r = shell_obj_rect(&s_bg, s_icon[i]);
        n += (size_t)snprintf(out + n, len - n, "icon \"%s\" %d,%d %dx%d%s\n", s_launchers[i].label,
                              r.x, r.y, r.w, r.h, s_avail[i] ? "" : " missing");
    }
    for (int i = 0; i < s_nvols && n < len; i++) {
        const espix_rect_t r = shell_obj_rect(&s_bg, s_vol_icon[i]);
        n += (size_t)snprintf(out + n, len - n, "volume \"%s\" %d,%d %dx%d\n", s_vols[i].label,
                              r.x, r.y, r.w, r.h);
    }
    return (n < len) ? n : len;
}
