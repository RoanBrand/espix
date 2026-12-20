/*
 * The taskbar along the bottom: the start button, a button per window in the order they
 * were opened (not the order they are stacked, so a button holds still when its window is
 * raised), and the clock. A window's button restores it, focuses it, or -- when it is the
 * one in front -- minimises it.
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "espix_fonts.h"
#include "espix_time.h"
#include "espix_icons.h"

#include "desk.h"

#define TASKS_MAX  16
#define TASK_MAX_W 180
#define START_W    40

static shell_layer_t s_bar;
static lv_obj_t     *s_start;
static lv_obj_t     *s_tasks;
static lv_obj_t     *s_clock;
static lv_obj_t     *s_btn[TASKS_MAX];
static desk_win_t   *s_win[TASKS_MAX];
static int           s_n;
static char          s_clock_txt[8];

/* "HH:MM" from the clock SNTP sets, and nothing until it has been set: before that it is a floor. */
static void clock_text(char *out, size_t len)
{
    const time_t now = time(NULL);
    struct tm    tm;

    if (!espix_time_is_synced() || localtime_r(&now, &tm) == NULL) {
        snprintf(out, len, "--:--");
        return;
    }
    strftime(out, len, "%H:%M", &tm);
}

static void start_clicked(lv_event_t *e)
{
    (void)e;
    shell_menu_show(!shell_menu_open());
}

static void task_clicked(lv_event_t *e)
{
    const int   i = (int)(intptr_t)lv_event_get_user_data(e);
    desk_win_t *w = (i >= 0 && i < s_n) ? s_win[i] : NULL;

    if (w == NULL) {
        return;
    }
    if (!desk_win_hidden(w) && w == desk_win_focused()) {
        desk_win_minimize(w);
    } else {
        desk_win_present(w);
    }
}

static lv_obj_t *task_button(int i)
{
    lv_obj_t *b = lv_obj_create(s_tasks);

    lv_obj_remove_style_all(b);
    theme_item(b);
    lv_obj_set_height(b, DESK_PANEL_H - 6);
    lv_obj_set_style_max_width(b, TASK_MAX_W, 0);
    lv_obj_set_width(b, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x24272E), 0);
    lv_obj_set_clickable(b, true);
    lv_obj_set_scrollable(b, false);
    lv_obj_add_event_cb(b, task_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(l, TASK_MAX_W - 20, 0);
    lv_obj_center(l);
    return b;
}

static void task_state(int i, desk_win_t *w)
{
    lv_obj_t *b = s_btn[i];
    lv_obj_t *l = lv_obj_get_child(b, 0);

    if (strcmp(lv_label_get_text(l), desk_win_title(w)) != 0) {
        lv_label_set_text(l, desk_win_title(w));
    }
    if (w == desk_win_focused() && !desk_win_hidden(w)) {
        lv_obj_add_state(b, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(b, LV_STATE_CHECKED);
    }
    lv_obj_set_style_text_color(l, desk_win_hidden(w) ? desk_pal.text_dim : desk_pal.text, 0);
}

/* The buttons follow the windows: rebuilt when the set changes, restyled otherwise. */
void shell_windows_changed(void)
{
    if (s_tasks == NULL) {
        return;
    }
    desk_win_t *now[TASKS_MAX];
    int         n = 0;

    for (desk_win_t *w = desk_win_first(); w != NULL && n < TASKS_MAX; w = desk_win_next(w)) {
        now[n++] = w;
    }
    bool same = (n == s_n);
    for (int i = 0; same && i < n; i++) {
        same = (now[i] == s_win[i]);
    }
    if (!same) {
        lv_obj_clean(s_tasks);
        for (int i = 0; i < n; i++) {
            s_win[i] = now[i];
            s_btn[i] = task_button(i);
        }
        s_n = n;
    }
    for (int i = 0; i < s_n; i++) {
        task_state(i, s_win[i]);
    }
}

bool panel_start(void)
{
    const int y = desk_canvas_h() - DESK_PANEL_H;

    if (!shell_layer_init(&s_bar, DESK_BAND_PANEL, 0, y, desk_canvas_w(), DESK_PANEL_H)) {
        return false;
    }
    lv_obj_t *scr = shell_layer_screen(&s_bar);

    lv_obj_set_style_bg_color(scr, desk_pal.panel, 0);
    lv_obj_set_style_border_side(scr, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(scr, 1, 0);
    lv_obj_set_style_border_color(scr, desk_pal.edge, 0);
    lv_obj_set_style_pad_hor(scr, 4, 0);
    lv_obj_set_style_pad_column(scr, 6, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* Our own mark, a disc with an "e": Espressif's logo is a trademark. */
    s_start = lv_obj_create(scr);
    lv_obj_remove_style_all(s_start);
    theme_item(s_start);
    lv_obj_set_size(s_start, START_W, DESK_PANEL_H - 6);
    lv_obj_set_style_pad_all(s_start, 0, 0);
    lv_obj_set_clickable(s_start, true);
    lv_obj_set_scrollable(s_start, false);
    lv_obj_add_event_cb(s_start, start_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *disc = lv_obj_create(s_start);
    lv_obj_remove_style_all(disc);
    lv_obj_set_size(disc, 22, 22);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(disc, desk_pal.accent, 0);
    lv_obj_set_clickable(disc, false);
    lv_obj_center(disc);

    lv_obj_t *e = lv_label_create(disc);
    lv_label_set_text(e, "e");
    lv_obj_set_style_text_font(e, &espix_font_ui_bold_16, 0);
    lv_obj_set_style_text_color(e, lv_color_white(), 0);
    lv_obj_align(e, LV_ALIGN_CENTER, 0, -1);

    s_tasks = lv_obj_create(scr);
    lv_obj_remove_style_all(s_tasks);
    lv_obj_set_height(s_tasks, LV_PCT(100));
    lv_obj_set_flex_grow(s_tasks, 1);
    lv_obj_set_flex_flow(s_tasks, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_tasks, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_tasks, 4, 0);
    lv_obj_set_scrollable(s_tasks, false);
    lv_obj_set_clickable(s_tasks, false);

    s_clock = lv_label_create(scr);
    lv_obj_set_width(s_clock, 56);
    lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_CENTER, 0);
    clock_text(s_clock_txt, sizeof(s_clock_txt));
    lv_label_set_text(s_clock, s_clock_txt);

    s_n = 0;
    shell_windows_changed();
    return true;
}

void panel_stop(void)
{
    shell_layer_free(&s_bar);
    s_start = s_tasks = s_clock = NULL;
    s_n = 0;
}

void panel_resized(void)
{
    (void)shell_layer_resize(&s_bar, 0, desk_canvas_h() - DESK_PANEL_H, desk_canvas_w(), DESK_PANEL_H);
}

void panel_tick(void)
{
    char now[8];

    clock_text(now, sizeof(now));
    if (s_clock != NULL && strcmp(now, s_clock_txt) != 0) {
        strlcpy(s_clock_txt, now, sizeof(s_clock_txt));
        lv_label_set_text(s_clock, s_clock_txt);
    }
}

void shell_panel_show(bool on)
{
    if (s_bar.layer != NULL) {
        shell_layer_show(&s_bar, on);
    }
}

desk_layer_t *shell_panel_layer(void)
{
    return s_bar.layer;
}

/* The start button's look follows the menu. */
void panel_menu_shown(bool on)
{
    if (s_start == NULL) {
        return;
    }
    if (on) {
        lv_obj_add_state(s_start, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(s_start, LV_STATE_CHECKED);
    }
}

size_t panel_describe(char *out, size_t len)
{
    if (s_start == NULL) {
        return 0;
    }
    espix_rect_t r = shell_obj_rect(&s_bar, s_start);
    size_t       n = (size_t)snprintf(out, len, "start %d,%d %dx%d\n", r.x, r.y, r.w, r.h);

    for (int i = 0; i < s_n && n < len; i++) {
        r = shell_obj_rect(&s_bar, s_btn[i]);
        n += (size_t)snprintf(out + n, len - n, "task \"%s\" %d,%d %dx%d\n",
                              desk_win_title(s_win[i]), r.x, r.y, r.w, r.h);
    }
    return (n < len) ? n : len;
}
