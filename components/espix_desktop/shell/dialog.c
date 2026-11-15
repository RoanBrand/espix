/*
 * The shell's two dialogs: asking before a restart or a power-off, and showing a starting
 * app's progress while its data downloads.
 *
 * The confirmation has no default button: Enter does nothing, so no single key can power
 * the board off. Escape cancels it, as it does any dialog.
 */

#include <stdio.h>

#include "espix_fonts.h"
#include "espix_kernel.h"

#include "desk.h"

static desk_win_t *s_confirm;
static bool        s_poweroff;

static desk_win_t *s_progress;
static lv_obj_t   *s_p_line1, *s_p_line2, *s_p_bar;

static bool confirm_key(desk_win_t *w, uint32_t keysym, bool down, void *ctx)
{
    (void)ctx;
    if (down && keysym == 0xFF1B) {
        desk_win_close(w);
    }
    return true;
}

static void confirm_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    s_confirm = NULL;
}

static const desk_win_ops_t s_confirm_ops = { .key = confirm_key, .close = confirm_close };

static void confirm_go(void *arg)
{
    (void)arg;
    if (s_poweroff) {
        espix_shutdown_poweroff(ESPIX_POWEROFF_MINUTES);
    } else {
        espix_shutdown_reboot();
    }
}

static void confirm_clicked(lv_event_t *e)
{
    const bool act = (bool)(intptr_t)lv_event_get_user_data(e);

    if (s_confirm != NULL) {
        desk_win_close(s_confirm);
    }
    if (act) {
        lv_async_call(confirm_go, NULL);
    }
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, bool act, bool danger)
{
    lv_obj_t *b = lv_button_create(parent);

    lv_obj_set_style_min_width(b, 96, 0);
    if (danger) {
        lv_obj_set_style_bg_color(b, desk_pal.danger, 0);
    } else {
        lv_obj_set_style_bg_color(b, desk_pal.hover, 0);
    }
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, confirm_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    return b;
}

void shell_confirm(bool poweroff)
{
    s_poweroff = poweroff;
    if (s_confirm != NULL) {
        desk_win_close(s_confirm);
    }
    s_confirm = desk_win_new(poweroff ? "Power off" : "Restart", 340, 130, &s_confirm_ops, NULL);
    if (s_confirm == NULL) {
        return;
    }
    lv_obj_t *c = desk_win_content(s_confirm);

    lv_obj_set_style_pad_all(c, 16, 0);
    lv_obj_set_style_pad_row(c, 8, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *h = lv_label_create(c);
    lv_label_set_text(h, poweroff ? "Power off the system?" : "Restart the system?");
    lv_obj_set_style_text_font(h, &espix_font_ui_bold_16, 0);

    lv_obj_t *t = lv_label_create(c);
    lv_label_set_text(t, poweroff ? "It stops, and comes back by itself." : "It restarts now.");
    lv_obj_set_style_text_color(t, desk_pal.text_dim, 0);

    lv_obj_t *row = lv_obj_create(c);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(row, 1);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(row, 8, 0);
    button(row, "Cancel", false, false);
    button(row, poweroff ? "Power off" : "Restart", true, true);
}

static void progress_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    s_progress = NULL;
}

static const desk_win_ops_t s_progress_ops = { .close = progress_close };

void shell_progress(const char *line1, const char *line2, int permille)
{
    if (s_progress == NULL) {
        s_progress = desk_win_new("Starting", 420, 110, &s_progress_ops, NULL);
        if (s_progress == NULL) {
            return;
        }
        lv_obj_t *c = desk_win_content(s_progress);

        lv_obj_set_style_pad_all(c, 14, 0);
        lv_obj_set_style_pad_row(c, 8, 0);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        s_p_line1 = lv_label_create(c);
        lv_obj_set_style_text_font(s_p_line1, &espix_font_ui_bold_14, 0);
        s_p_line2 = lv_label_create(c);
        lv_obj_set_style_text_color(s_p_line2, desk_pal.text_dim, 0);
        s_p_bar = lv_bar_create(c);
        lv_obj_set_size(s_p_bar, LV_PCT(100), 10);
        lv_bar_set_range(s_p_bar, 0, 1000);
    }
    lv_label_set_text(s_p_line1, line1);
    lv_label_set_text(s_p_line2, line2);
    lv_bar_set_value(s_p_bar, permille > 0 ? permille : 0, LV_ANIM_OFF);
    desk_win_present(s_progress);
}

void dialog_stop(void)
{
    s_confirm  = NULL;
    s_progress = NULL;
}
