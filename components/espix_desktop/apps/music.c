/*
 * Music: a window over espix_audio_play(). The engine decodes and plays on its own task;
 * this names the file, follows its state, and sets the volume. Closing it stops the track.
 */

#include <stdio.h>
#include <string.h>

#include "espix_audio.h"
#include "espix_fonts.h"
#include "espix_icons.h"
#include "espix_kernel.h"

#include "desk.h"

#define TAG "music"

static desk_win_t *s_win;
static lv_obj_t   *s_title, *s_state, *s_err, *s_slider, *s_vol;
static lv_timer_t *s_poll;
static char        s_path[ESPIX_PATH_MAX];

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return (b != NULL && b[1] != '\0') ? b + 1 : path;
}

static void refresh(void)
{
    const int v = espix_audio_get_volume();

    if (strcmp(lv_label_get_text(s_state), espix_audio_state()) != 0) {
        lv_label_set_text(s_state, espix_audio_state());
    }
    if (lv_slider_get_value(s_slider) != v && !lv_obj_has_state(s_slider, LV_STATE_PRESSED)) {
        lv_slider_set_value(s_slider, v, LV_ANIM_OFF);
    }
    lv_label_set_text_fmt(s_vol, "%d%%", v);
}

static void poll_cb(lv_timer_t *t)
{
    (void)t;
    refresh();
}

static void play(const char *path)
{
    const esp_err_t err = espix_audio_play(path);

    strlcpy(s_path, path, sizeof(s_path));
    lv_label_set_text(s_title, base_name(path));
    if (err == ESP_ERR_INVALID_STATE) {
        lv_label_set_text(s_err, "No audio sink connected");
    } else if (err != ESP_OK) {
        lv_label_set_text_fmt(s_err, "Cannot play: %s", esp_err_to_name(err));
    } else {
        lv_label_set_text(s_err, "");
    }
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: %s", path, err == ESP_OK ? "playing" : esp_err_to_name(err));
    refresh();
}

static void stop_clicked(lv_event_t *e)
{
    (void)e;
    (void)espix_audio_stop();
    refresh();
}

static void volume_changed(lv_event_t *e)
{
    (void)espix_audio_set_volume(lv_slider_get_value(lv_event_get_target_obj(e)));
    refresh();
}

static void music_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    if (s_poll != NULL) {
        lv_timer_delete(s_poll);
        s_poll = NULL;
    }
    (void)espix_audio_stop();
    s_path[0] = '\0';
    s_win     = NULL;
}

static const desk_win_ops_t s_ops = { .close = music_close };

void music_open(const char *path)
{
    if (s_win == NULL) {
        s_win = desk_win_new("Music", 420, 190, &s_ops, NULL);
        if (s_win == NULL) {
            return;
        }
        lv_obj_t *c = desk_win_content(s_win);
        lv_obj_set_style_pad_all(c, 16, 0);
        lv_obj_set_style_pad_row(c, 10, 0);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);

        lv_obj_t *head = lv_obj_create(c);
        lv_obj_remove_style_all(head);
        lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(head, 12, 0);
        lv_obj_t *icon = theme_icon(head, ESPIX_ICON_MUSIC, 24);
        lv_obj_set_style_text_color(icon, desk_pal.title_focus, 0);
        lv_obj_t *col = lv_obj_create(head);
        lv_obj_remove_style_all(col);
        lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        s_title = lv_label_create(col);
        lv_obj_set_width(s_title, LV_PCT(100));
        lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_font(s_title, &espix_font_ui_bold_16, 0);
        lv_label_set_text(s_title, "Nothing playing");
        s_state = lv_label_create(col);
        lv_obj_set_style_text_color(s_state, desk_pal.text_dim, 0);
        lv_label_set_text(s_state, "");

        lv_obj_t *row = lv_obj_create(c);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);
        lv_obj_set_style_pad_ver(row, 6, 0);
        theme_icon(row, ESPIX_ICON_VOLUME_2, 16);
        s_slider = lv_slider_create(row);
        lv_obj_set_flex_grow(s_slider, 1);
        lv_slider_set_range(s_slider, 0, 100);
        lv_obj_add_event_cb(s_slider, volume_changed, LV_EVENT_VALUE_CHANGED, NULL);
        s_vol = lv_label_create(row);
        lv_obj_set_width(s_vol, 44);

        lv_obj_t *bar = lv_obj_create(c);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        s_err = lv_label_create(bar);
        lv_obj_set_style_text_color(s_err, desk_pal.danger, 0);
        lv_label_set_text(s_err, "");
        lv_obj_t *stop = lv_button_create(bar);
        lv_obj_add_event_cb(stop, stop_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *sl = lv_label_create(stop);
        lv_label_set_text(sl, "Stop");

        s_poll = lv_timer_create(poll_cb, 1000, NULL);
        refresh();
    }
    if (path != NULL && path[0] != '\0') {
        play(path);
    }
    desk_win_present(s_win);
}
