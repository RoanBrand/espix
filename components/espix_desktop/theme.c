/*
 * How the desktop looks, in one place: the palette, the fonts, the styles the shell and
 * the apps share. On LVGL's default theme, dark, with espix's colours and fonts over it.
 */

#include "espix_fonts.h"

#include "desk.h"

const desk_palette_t desk_pal = {
    .desktop     = LV_COLOR_MAKE(0x1F, 0x29, 0x37),
    .win_bg      = LV_COLOR_MAKE(0x1C, 0x1E, 0x23),
    .edge        = LV_COLOR_MAKE(0x3B, 0x40, 0x4A),
    .title       = LV_COLOR_MAKE(0x26, 0x29, 0x30),
    .title_focus = LV_COLOR_MAKE(0x35, 0x84, 0xE4),
    .text        = LV_COLOR_MAKE(0xE8, 0xEA, 0xED),
    .text_dim    = LV_COLOR_MAKE(0x9A, 0xA0, 0xA6),
    .panel       = LV_COLOR_MAKE(0x15, 0x17, 0x1C),
    .hover       = LV_COLOR_MAKE(0x34, 0x39, 0x43),
    .accent      = LV_COLOR_MAKE(0xE0, 0x30, 0x2F),
    .danger      = LV_COLOR_MAKE(0xC0, 0x39, 0x2B),
};

static lv_theme_t *s_theme;
static lv_style_t  s_panel;
static lv_style_t  s_item;
static lv_style_t  s_item_hover;
static lv_style_t  s_item_focus;
static lv_style_t  s_scrollbar;
static bool        s_ready;

void theme_init(void)
{
    if (s_ready) {
        return;
    }
    lv_style_init(&s_panel);
    lv_style_set_bg_color(&s_panel, desk_pal.win_bg);
    lv_style_set_bg_opa(&s_panel, LV_OPA_COVER);
    lv_style_set_border_width(&s_panel, 0);
    lv_style_set_radius(&s_panel, 0);
    lv_style_set_pad_all(&s_panel, 0);
    lv_style_set_pad_row(&s_panel, 0);
    lv_style_set_pad_column(&s_panel, 0);
    lv_style_set_text_color(&s_panel, desk_pal.text);

    lv_style_init(&s_item);
    lv_style_set_radius(&s_item, 4);
    lv_style_set_bg_opa(&s_item, LV_OPA_TRANSP);
    lv_style_set_border_width(&s_item, 0);
    lv_style_set_shadow_width(&s_item, 0);
    lv_style_set_pad_hor(&s_item, 10);
    lv_style_set_pad_ver(&s_item, 4);
    lv_style_set_text_color(&s_item, desk_pal.text);

    lv_style_init(&s_item_hover);
    lv_style_set_bg_color(&s_item_hover, desk_pal.hover);
    lv_style_set_bg_opa(&s_item_hover, LV_OPA_COVER);

    lv_style_init(&s_item_focus);
    lv_style_set_bg_color(&s_item_focus, desk_pal.title_focus);
    lv_style_set_bg_opa(&s_item_focus, LV_OPA_COVER);
    lv_style_set_text_color(&s_item_focus, lv_color_white());

    lv_style_init(&s_scrollbar);
    lv_style_set_width(&s_scrollbar, 8);
    lv_style_set_radius(&s_scrollbar, 4);
    lv_style_set_pad_right(&s_scrollbar, 2);
    lv_style_set_pad_ver(&s_scrollbar, 2);
    lv_style_set_bg_color(&s_scrollbar, lv_color_hex(0x6B7078));
    lv_style_set_bg_opa(&s_scrollbar, LV_OPA_80);
    s_ready = true;
}

void theme_apply(lv_display_t *d)
{
    theme_init();
    if (s_theme == NULL) {
        s_theme = lv_theme_default_init(d, desk_pal.title_focus, desk_pal.accent, true,
                                        &espix_font_ui_14);
    }
    lv_display_set_theme(d, s_theme);

    lv_obj_t *scr = lv_display_get_screen_active(d);
    lv_obj_add_style(scr, &s_panel, 0);
    lv_obj_add_style(scr, &s_scrollbar, LV_PART_SCROLLBAR);
    lv_obj_set_scrollable(scr, false);
    lv_obj_set_style_bg_opa(lv_display_get_layer_top(d), LV_OPA_TRANSP, 0);
}

/* LVGL is going: its default theme goes with it. */
void theme_stop(void)
{
    s_theme = NULL;
}

lv_style_t *theme_style_panel(void)     { return &s_panel; }
lv_style_t *theme_style_scrollbar(void) { return &s_scrollbar; }

lv_style_t *theme_style_item(void)
{
    return &s_item;
}

/* The item style with its hover and focus states, on any object. */
void theme_item(lv_obj_t *o)
{
    lv_obj_add_style(o, &s_item, 0);
    lv_obj_add_style(o, &s_item_hover, LV_STATE_HOVERED);
    lv_obj_add_style(o, &s_item_focus, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(o, &s_item_focus, LV_STATE_CHECKED);
    /* Hovered outranks checked by LVGL's state order: a chosen row stays chosen under the pointer. */
    lv_obj_add_style(o, &s_item_focus, LV_STATE_CHECKED | LV_STATE_HOVERED);
}

lv_obj_t *theme_icon(lv_obj_t *parent, const char *icon, int size)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_label_set_text_static(l, icon);
    lv_obj_set_style_text_font(l, size >= 48 ? &espix_font_icons_48
                                  : size >= 24 ? &espix_font_icons_24
                                               : &espix_font_icons_16, 0);
    return l;
}
