/* About: what this is, in a small window of its own. */

#include <stdio.h>

#include "esp_idf_version.h"

#include "espix_fonts.h"
#include "espix_kernel.h"

#include "desk.h"

static desk_win_t *s_win;

static void about_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    s_win = NULL;
}

static const desk_win_ops_t s_ops = { .close = about_close };

void about_open(const char *path)
{
    (void)path;
    if (s_win != NULL) {
        desk_win_present(s_win);
        return;
    }
    s_win = desk_win_new("About", 320, 150, &s_ops, NULL);
    if (s_win == NULL) {
        return;
    }
    lv_obj_t *c = desk_win_content(s_win);

    lv_obj_set_style_pad_all(c, 16, 0);
    lv_obj_set_style_pad_row(c, 6, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *h = lv_label_create(c);
    lv_label_set_text(h, "espix");
    lv_obj_set_style_text_font(h, &espix_font_ui_bold_16, 0);

    char line[96];
    lv_obj_t *v = lv_label_create(c);
    snprintf(line, sizeof(line), "%s on ESP-IDF %s", espix_version(), esp_get_idf_version());
    lv_label_set_text(v, line);
    lv_obj_set_style_text_color(v, desk_pal.text_dim, 0);

    lv_obj_t *d = lv_label_create(c);
    snprintf(line, sizeof(line), "Desktop drawn with LVGL %d.%d.%d", LVGL_VERSION_MAJOR,
             LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
    lv_label_set_text(d, line);
    lv_obj_set_style_text_color(d, desk_pal.text_dim, 0);
}
