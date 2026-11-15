/* LVGL's default font, for widgets no theme or style gives one: espix's UI font. */
#pragma once

#define LV_FONT_CUSTOM_DECLARE LV_FONT_DECLARE(espix_font_ui_14)
#undef LV_FONT_DEFAULT
#define LV_FONT_DEFAULT &espix_font_ui_14
