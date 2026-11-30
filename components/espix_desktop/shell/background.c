/*
 * The icons down the desktop's left edge -- the entries in ~/Desktop (launchers.c), then the
 * volumes mounted for the user. A click selects, a double click opens; an entry whose program
 * is not installed shows greyed. The column follows ~/Desktop as files come and go. The rest of
 * the background is the compositor's plain colour, so only this column is a surface.
 */

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "espix_fonts.h"
#include "espix_fs.h"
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

/* The entries shown; more are left out, the column being one screen high. */
#define ICON_MAX 8

static shell_layer_t s_bg;
static lv_obj_t     *s_column;
static desk_entry_t *s_ent;             /* ICON_MAX of them, in PSRAM */
static int           s_nent;
static uint32_t      s_ent_stamp;
static uint32_t      s_fs_changes;      /* espix_fs_changes() when the column was last checked */
static lv_obj_t     *s_icon[ICON_MAX];
static bool          s_avail[ICON_MAX];
static espix_place_t s_vols[ESPIX_PLACES_MAX];
static lv_obj_t     *s_vol_icon[ESPIX_PLACES_MAX];
static int           s_nvols;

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
    if (i >= 0 && i < s_nent) {
        s_avail[i] = entry_installed(&s_ent[i]);
        if (s_avail[i]) {
            entry_launch(&s_ent[i]);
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

/* The entries' icons, then the volumes', the column emptied first. */
static void column_build(void)
{
    lv_obj_clean(s_column);
    memset(s_icon, 0, sizeof(s_icon));
    memset(s_vol_icon, 0, sizeof(s_vol_icon));
    s_nvols = 0;
    s_nent  = (s_ent != NULL) ? entries_desktop(s_ent, ICON_MAX) : 0;
    for (int i = 0; i < s_nent; i++) {
        s_avail[i] = entry_installed(&s_ent[i]);
        s_icon[i]  = icon_new(s_ent[i].name, entry_glyph(&s_ent[i], true), s_ent[i].colour, i);
        if (!s_avail[i]) {
            lv_obj_add_state(s_icon[i], LV_STATE_DISABLED);
        }
    }
    vols_build();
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

    if (s_ent == NULL) {
        s_ent = heap_caps_calloc(ICON_MAX, sizeof(*s_ent), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_fs_changes = espix_fs_changes();
    s_ent_stamp  = entries_desktop_stamp();
    column_build();
    return true;
}

void background_stop(void)
{
    shell_layer_free(&s_bg);
    heap_caps_free(s_ent);
    s_ent    = NULL;
    s_nent   = 0;
    s_column = NULL;
    s_nvols  = 0;
    memset(s_icon, 0, sizeof(s_icon));
    memset(s_vol_icon, 0, sizeof(s_vol_icon));
}

void background_resized(void)
{
    (void)shell_layer_resize(&s_bg, 0, 0, COL_W, shell_work_h());
}

/* Nothing written anywhere since the last look, nothing to look for: the checks open files. */
void background_tick(void)
{
    const uint32_t changes = espix_fs_changes();

    vols_refresh();
    if (changes == s_fs_changes) {
        return;
    }
    s_fs_changes = changes;

    const uint32_t stamp = entries_desktop_stamp();

    if (stamp != s_ent_stamp) {
        s_ent_stamp = stamp;
        column_build();
        return;
    }
    for (int i = 0; i < s_nent; i++) {
        const bool now = entry_installed(&s_ent[i]);

        if (now != s_avail[i]) {
            s_avail[i] = now;
            if (now) {
                lv_obj_remove_state(s_icon[i], LV_STATE_DISABLED);
            } else {
                lv_obj_add_state(s_icon[i], LV_STATE_DISABLED);
            }
        }
    }
}

size_t background_describe(char *out, size_t len)
{
    size_t n = 0;

    for (int i = 0; i < s_nent && n < len; i++) {
        const espix_rect_t r = shell_obj_rect(&s_bg, s_icon[i]);
        n += (size_t)snprintf(out + n, len - n, "icon \"%s\" %d,%d %dx%d%s\n", s_ent[i].name,
                              r.x, r.y, r.w, r.h, s_avail[i] ? "" : " missing");
    }
    for (int i = 0; i < s_nvols && n < len; i++) {
        const espix_rect_t r = shell_obj_rect(&s_bg, s_vol_icon[i]);
        n += (size_t)snprintf(out + n, len - n, "volume \"%s\" %d,%d %dx%d\n", s_vols[i].label,
                              r.x, r.y, r.w, r.h);
    }
    return (n < len) ? n : len;
}
