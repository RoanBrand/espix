/*
 * Settings: the screen, the network, Bluetooth and audio.
 *
 * Queries into other stacks (the network's tables, a Bluetooth controller) run on a task of
 * their own and never on the desktop's: a controller that stops answering leaves the panel
 * showing what it had, not a frozen desktop. Their results are copied in under the desktop
 * lock and the section is rebuilt on the desktop's task.
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_audio.h"
#include "espix_audio_sink.h"
#include "espix_bt.h"
#include "espix_fonts.h"
#include "espix_icons.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_task.h"

#include "desk.h"

#define TAG "settings"

#define NAV_W 150

typedef enum { SEC_SCREEN, SEC_NETWORK, SEC_BLUETOOTH, SEC_AUDIO, SEC_COUNT } section_t;

static const char *const s_sec_names[SEC_COUNT] = { "Screen", "Network", "Bluetooth", "Audio" };
static const char *const s_sec_icons[SEC_COUNT] = {
    ESPIX_ICON_MONITOR, ESPIX_ICON_NETWORK, ESPIX_ICON_BLUETOOTH, ESPIX_ICON_SPEAKER,
};

static const struct { int w, h; } s_modes[] = {
    { 320, 240 }, { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 800 },
};
#define NMODES ((int)(sizeof(s_modes) / sizeof(s_modes[0])))

typedef enum { BTA_NONE, BTA_ON, BTA_OFF, BTA_SCAN_ON, BTA_SCAN_OFF, BTA_CONNECT, BTA_DISCONNECT,
               BTA_UNPAIR } bt_act_t;

static desk_win_t *s_win;
static lv_obj_t   *s_nav[SEC_COUNT];
static lv_obj_t   *s_pane;
static lv_obj_t   *s_playback;          /* the Playback value, followed by a timer */
static lv_timer_t *s_tick;
static section_t   s_sec;

/* The resolution being chosen, applied, and the countdown back. */
static int        s_choose = -1;
static int        s_prev_w, s_prev_h;
static int        s_left;
static lv_timer_t *s_revert;

/* What the refresh task found, copied in under the desktop lock. */
static espix_ifinfo_t s_ifs[8];
static int            s_nif;
static uint32_t       s_gw;
static char           s_gw_if[ESPIX_IF_NAME_MAX];
static char           s_dns[ESPIX_IP4STR_MAX * 4];
static espix_bt_dev_t s_devs[8];
static int            s_ndev;
static int            s_dev_sel = -1;
static char           s_bt_note[64];

/* The refresh task's own. */
static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool              s_running, s_again;
static volatile bt_act_t s_bt_act;
static uint8_t           s_bt_bda[ESPIX_BDA_LEN];

static void rebuild_soon(void);

/* ------------------------------------------------------------------ */
/* The refresh task                                                    */
/* ------------------------------------------------------------------ */

static void bt_perform(void)
{
    portENTER_CRITICAL(&s_mux);
    const bt_act_t act = s_bt_act;
    uint8_t        bda[ESPIX_BDA_LEN];
    memcpy(bda, s_bt_bda, sizeof(bda));
    portEXIT_CRITICAL(&s_mux);
    if (act == BTA_NONE) {
        return;
    }
    esp_err_t err = ESP_OK;
    switch (act) {
    case BTA_ON:         err = espix_bt_ready() ? ESP_OK : espix_bt_init(); break;
    case BTA_OFF:        err = espix_bt_shutdown(); break;
    case BTA_SCAN_ON:    err = espix_bt_scan(true); break;
    case BTA_SCAN_OFF:   err = espix_bt_scan(false); break;
    case BTA_CONNECT:    err = espix_bt_connect(bda); break;
    case BTA_DISCONNECT: err = espix_bt_disconnect(bda); break;
    case BTA_UNPAIR:     err = espix_bt_remove(bda); break;
    default:             break;
    }
    desk_lock();
    if (err == ESP_OK) {
        s_bt_note[0] = '\0';
    } else if (act == BTA_ON && espix_bt_last_error()[0] != '\0') {
        snprintf(s_bt_note, sizeof(s_bt_note), "%s", espix_bt_last_error());
    } else {
        snprintf(s_bt_note, sizeof(s_bt_note), "failed: %s", esp_err_to_name(err));
    }
    desk_unlock();
    portENTER_CRITICAL(&s_mux);
    s_bt_act = BTA_NONE;
    portEXIT_CRITICAL(&s_mux);
}

static void refresh_data(void)
{
    static espix_ifinfo_t ifs[8];
    static espix_bt_dev_t devs[8];
    char                  gw_if[ESPIX_IF_NAME_MAX] = "";
    char                  dns_txt[sizeof(s_dns)] = "";
    uint32_t              gw = 0, dns[3];
    char                  one[ESPIX_IP4STR_MAX];

    const int    nif    = (int)espix_net_iflist(ifs, 8);
    const bool   has_gw = espix_net_default_route(gw_if, sizeof(gw_if), &gw);
    const size_t nd     = espix_net_dns(dns, 3);
    for (size_t i = 0; i < nd; i++) {
        if (i != 0) {
            strlcat(dns_txt, ", ", sizeof(dns_txt));
        }
        strlcat(dns_txt, espix_net_ip4str(dns[i], one, sizeof(one)), sizeof(dns_txt));
    }
    const int ndev = espix_bt_ready() ? (int)espix_bt_devices(devs, 8) : 0;

    desk_lock();
    memcpy(s_ifs, ifs, sizeof(s_ifs));
    s_nif = nif;
    s_gw  = has_gw ? gw : 0;
    strlcpy(s_gw_if, gw_if, sizeof(s_gw_if));
    strlcpy(s_dns, dns_txt[0] != '\0' ? dns_txt : "none", sizeof(s_dns));
    memcpy(s_devs, devs, sizeof(s_devs));
    s_ndev = ndev;
    if (s_dev_sel >= s_ndev) {
        s_dev_sel = -1;
    }
    desk_unlock();
}

static void rebuild_call(void *arg)
{
    (void)arg;
    if (s_win != NULL) {
        rebuild_soon();
    }
}

static void refresh_task(void *arg)
{
    (void)arg;
    for (;;) {
        bt_perform();
        refresh_data();
        (void)espix_desktop_post(rebuild_call, NULL);

        portENTER_CRITICAL(&s_mux);
        const bool again = s_again;
        s_again = false;
        if (!again) {
            s_running = false;
        }
        portEXIT_CRITICAL(&s_mux);
        if (!again) {
            return;
        }
    }
}

/* Fresh data, on the refresh task; never waited for. */
static void refresh(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool running = s_running;
    if (running) {
        s_again = true;
    } else {
        s_running = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (running) {
        return;
    }
    if (espix_kthread_start(&(const espix_kthread_t){
            .name = "espix:set-ref", .fn = refresh_task, .stack = 6144, .priority = 2,
            .core = tskNO_AFFINITY }, NULL) != ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s_running = false;
        s_bt_act  = BTA_NONE;
        portEXIT_CRITICAL(&s_mux);
        espix_klog(ESPIX_KLOG_WARN, TAG, "no task to refresh the panel");
    }
}

/* One Bluetooth action for the refresh task; false while one is pending. */
static bool bt_request(bt_act_t act, const uint8_t *bda)
{
    portENTER_CRITICAL(&s_mux);
    const bool idle = (s_bt_act == BTA_NONE);
    if (idle) {
        s_bt_act = act;
        if (bda != NULL) {
            memcpy(s_bt_bda, bda, sizeof(s_bt_bda));
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (idle) {
        refresh();
        rebuild_soon();
    }
    return idle;
}

/* ------------------------------------------------------------------ */
/* Building blocks                                                     */
/* ------------------------------------------------------------------ */

static lv_obj_t *heading(const char *text)
{
    lv_obj_t *l = lv_label_create(s_pane);

    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &espix_font_ui_bold_16, 0);
    lv_obj_set_style_pad_bottom(l, 4, 0);
    return l;
}

static lv_obj_t *group_label(const char *text)
{
    lv_obj_t *l = lv_label_create(s_pane);

    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &espix_font_ui_bold_14, 0);
    lv_obj_set_style_text_color(l, desk_pal.text_dim, 0);
    lv_obj_set_style_pad_top(l, 10, 0);
    return l;
}

static lv_obj_t *row(void)
{
    lv_obj_t *r = lv_obj_create(s_pane);

    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(r, 30, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, 10, 0);
    return r;
}

/* A name on the left and a value on the right; returns the value. */
static lv_obj_t *field(const char *name, const char *value, bool on)
{
    lv_obj_t *r = row();
    lv_obj_t *n = lv_label_create(r);
    lv_label_set_text(n, name);
    lv_obj_set_flex_grow(n, 1);
    lv_obj_t *v = lv_label_create(r);
    lv_label_set_text(v, value);
    lv_obj_set_style_text_color(v, on ? desk_pal.text : desk_pal.text_dim, 0);
    return v;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, int arg, bool on)
{
    lv_obj_t *b = lv_button_create(parent);

    lv_obj_set_height(b, 30);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)arg);
    if (!on) {
        lv_obj_add_state(b, LV_STATE_DISABLED);
    }
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static void note(const char *text)
{
    lv_obj_t *l = lv_label_create(s_pane);

    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &espix_font_ui_12, 0);
    lv_obj_set_style_text_color(l, desk_pal.text_dim, 0);
}

/* ------------------------------------------------------------------ */
/* Screen                                                              */
/* ------------------------------------------------------------------ */

static void revert_cb(lv_timer_t *t)
{
    (void)t;
    if (--s_left <= 0) {
        lv_timer_pause(s_revert);
        s_left = 0;
        (void)espix_display_resize(s_prev_w, s_prev_h);
    }
    rebuild_soon();
}

static void mode_chosen(lv_event_t *e)
{
    s_choose = (int)lv_dropdown_get_selected(lv_event_get_target_obj(e));
}

static void screen_action(lv_event_t *e)
{
    const int act = (int)(intptr_t)lv_event_get_user_data(e);

    switch (act) {
    case 0:                                         /* Apply */
        if (s_choose < 0 || s_choose >= NMODES) {
            return;
        }
        s_prev_w = desk_canvas_w();
        s_prev_h = desk_canvas_h();
        if (espix_display_resize(s_modes[s_choose].w, s_modes[s_choose].h) == ESP_OK) {
            s_left = 10;
            lv_timer_reset(s_revert);
            lv_timer_resume(s_revert);
        }
        break;
    case 1:                                         /* Keep */
        s_left = 0;
        lv_timer_pause(s_revert);
        break;
    case 2:                                         /* Revert now */
        s_left = 0;
        lv_timer_pause(s_revert);
        (void)espix_display_resize(s_prev_w, s_prev_h);
        break;
    }
    rebuild_soon();
}

static void build_screen(void)
{
    char buf[48];

    heading("Display");
    snprintf(buf, sizeof(buf), "%d \xC3\x97 %d", desk_canvas_w(), desk_canvas_h());
    field("Current size", buf, true);

    if (s_left > 0) {
        snprintf(buf, sizeof(buf), "%d \xC3\x97 %d in %d s", s_prev_w, s_prev_h, s_left);
        field("Keep this size, or revert to", buf, true);
        lv_obj_t *r = row();
        button(r, "Keep", screen_action, 1, true);
        button(r, "Revert now", screen_action, 2, true);
        return;
    }
    group_label("Resolution");
    lv_obj_t *r  = row();
    lv_obj_t *dd = lv_dropdown_create(r);
    char      opts[NMODES * 16] = "";
    int       cur = 0;
    for (int i = 0; i < NMODES; i++) {
        snprintf(buf, sizeof(buf), "%s%d \xC3\x97 %d", i ? "\n" : "", s_modes[i].w, s_modes[i].h);
        strlcat(opts, buf, sizeof(opts));
        if (s_modes[i].w == desk_canvas_w() && s_modes[i].h == desk_canvas_h()) {
            cur = i;
        }
    }
    lv_dropdown_set_options(dd, opts);
    lv_dropdown_set_selected(dd, (uint32_t)(s_choose >= 0 ? s_choose : cur));
    lv_obj_set_width(dd, 180);
    lv_obj_add_event_cb(dd, mode_chosen, LV_EVENT_VALUE_CHANGED, NULL);
    s_choose = (int)lv_dropdown_get_selected(dd);
    button(r, "Apply", screen_action, 0, true);
    note("A new size is undone after 10 seconds unless kept, so a size the viewer cannot show "
         "puts itself back.");

    group_label("Colour depth");
    lv_obj_t *r2 = row();
    lv_obj_t *cd = lv_dropdown_create(r2);
    lv_dropdown_set_options(cd, "High colour (RGB565, 16-bit)\nFull colour (RGB888, 24-bit)");
    lv_obj_set_width(cd, 280);
    lv_obj_add_state(cd, LV_STATE_DISABLED);
    note("16-bit is what the screen is drawn in; 24-bit is not offered yet.");
}

/* ------------------------------------------------------------------ */
/* Network                                                             */
/* ------------------------------------------------------------------ */

static void build_network(void)
{
    char ip[ESPIX_IP4STR_MAX], v[64];

    heading("Network");
    group_label("Interfaces");
    for (int i = 0; i < s_nif; i++) {
        if (!s_ifs[i].has_addr) {
            snprintf(v, sizeof(v), "%s", s_ifs[i].up ? "no address" : "down");
        } else {
            snprintf(v, sizeof(v), "%s/%d", espix_net_ip4str(s_ifs[i].ip, ip, sizeof(ip)),
                     espix_net_prefix_len(s_ifs[i].netmask));
        }
        field(s_ifs[i].name, v, s_ifs[i].has_addr);
    }
    group_label("Routing and names");
    snprintf(v, sizeof(v), "%s via %s", s_gw != 0 ? espix_net_ip4str(s_gw, ip, sizeof(ip)) : "none",
             s_gw != 0 ? s_gw_if : "-");
    field("Default route", v, s_gw != 0);
    field("Nameservers", s_dns, strcmp(s_dns, "none") != 0);
    field("Hostname", espix_net_hostname(), true);
}

/* ------------------------------------------------------------------ */
/* Bluetooth                                                           */
/* ------------------------------------------------------------------ */

static void bt_power(lv_event_t *e)
{
    (void)e;
    (void)bt_request(espix_bt_ready() ? BTA_OFF : BTA_ON, NULL);
}

static void bt_action(lv_event_t *e)
{
    const int act = (int)(intptr_t)lv_event_get_user_data(e);

    if (act == BTA_SCAN_ON || act == BTA_SCAN_OFF) {
        (void)bt_request((bt_act_t)act, NULL);
    } else if (s_dev_sel >= 0 && s_dev_sel < s_ndev) {
        if (bt_request((bt_act_t)act, s_devs[s_dev_sel].bda) && act == BTA_UNPAIR) {
            s_dev_sel = -1;
        }
    }
}

static void dev_clicked(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);

    s_dev_sel = (s_dev_sel == i) ? -1 : i;
    rebuild_soon();
}

static void build_bluetooth(void)
{
    const bool     ready = espix_bt_ready();
    const bt_act_t busy  = s_bt_act;

    heading("Bluetooth");
    lv_obj_t *r = row();
    lv_obj_t *l = lv_label_create(r);
    lv_label_set_text(l, "Bluetooth");
    lv_obj_set_flex_grow(l, 1);
    lv_obj_t *sw = lv_switch_create(r);
    if (ready) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    if (busy != BTA_NONE) {
        lv_obj_add_state(sw, LV_STATE_DISABLED);
    }
    lv_obj_add_event_cb(sw, bt_power, LV_EVENT_VALUE_CHANGED, NULL);

    field("Adapter", busy == BTA_ON ? "turning on..." : busy == BTA_OFF ? "turning off..."
                     : s_bt_note[0] != '\0' ? s_bt_note : ready ? "ready" : "off", ready);
    lv_obj_t *sr = row();
    lv_obj_t *sl = lv_label_create(sr);
    lv_label_set_text(sl, espix_bt_scanning() ? "Scanning for devices" : "Not scanning");
    lv_obj_set_flex_grow(sl, 1);
    button(sr, espix_bt_scanning() ? "Stop" : "Scan", bt_action,
           espix_bt_scanning() ? BTA_SCAN_OFF : BTA_SCAN_ON, ready);

    group_label("Devices");
    if (s_ndev == 0) {
        note(ready ? "None paired or seen yet." : "Bluetooth is off.");
    }
    for (int i = 0; i < s_ndev; i++) {
        lv_obj_t *d = row();
        theme_item(d);
        lv_obj_set_clickable(d, true);
        if (i == s_dev_sel) {
            lv_obj_add_state(d, LV_STATE_CHECKED);
        }
        lv_obj_add_event_cb(d, dev_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        theme_icon(d, ESPIX_ICON_SPEAKER, 16);
        lv_obj_t *n = lv_label_create(d);
        lv_label_set_text(n, s_devs[i].name[0] != '\0' ? s_devs[i].name : "(unnamed)");
        lv_obj_set_flex_grow(n, 1);
        lv_obj_t *st = lv_label_create(d);
        lv_label_set_text(st, s_devs[i].connected ? "connected" : s_devs[i].bonded ? "paired" : "seen");
    }
    lv_obj_t *br = row();
    button(br, "Connect", bt_action, BTA_CONNECT, s_dev_sel >= 0);
    button(br, "Disconnect", bt_action, BTA_DISCONNECT, s_dev_sel >= 0);
    button(br, "Unpair", bt_action, BTA_UNPAIR, s_dev_sel >= 0);
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

static void master_changed(lv_event_t *e)
{
    (void)espix_audio_set_volume(lv_slider_get_value(lv_event_get_target_obj(e)));
}

static void device_changed(lv_event_t *e)
{
    (void)espix_audio_sink_volume(lv_slider_get_value(lv_event_get_target_obj(e)));
}

static void sink_clicked(lv_event_t *e)
{
    const espix_audio_sink_ops_t *sinks[8];
    const size_t ns = espix_audio_sink_list(sinks, 8);
    const int    i  = (int)(intptr_t)lv_event_get_user_data(e);

    if (i >= 0 && (size_t)i < ns) {
        (void)espix_audio_sink_select(sinks[i]->name);
    }
    rebuild_soon();
}

static void audio_action(lv_event_t *e)
{
    if ((int)(intptr_t)lv_event_get_user_data(e) == 0) {
        (void)espix_audio_stop();
    } else {
        (void)espix_audio_tone_async(440, 3, true);
    }
}

static lv_obj_t *slider_row(const char *name, int value, bool on, lv_event_cb_t cb)
{
    lv_obj_t *r = row();
    lv_obj_t *l = lv_label_create(r);
    lv_label_set_text(l, name);
    lv_obj_set_width(l, 130);
    lv_obj_t *s = lv_slider_create(r);
    lv_obj_set_flex_grow(s, 1);
    lv_slider_set_range(s, 0, 100);
    lv_slider_set_value(s, value < 0 ? 0 : value, LV_ANIM_OFF);
    if (!on) {
        lv_obj_add_state(s, LV_STATE_DISABLED);
    }
    lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* The knob is centred on the track's end and the row clips: leave it room. */
    lv_obj_set_style_pad_right(r, 12, 0);
    return s;
}

static void build_audio(void)
{
    const espix_audio_sink_ops_t *sinks[8];
    const size_t                  ns  = espix_audio_sink_list(sinks, 8);
    const espix_audio_sink_ops_t *cur = espix_audio_sink_default();
    const int                     sv  = espix_audio_sink_volume_get();

    heading("Audio");
    field("Output", cur != NULL ? (cur->label != NULL ? cur->label : cur->name) : "none", cur != NULL);
    s_playback = field("Playback", espix_audio_state(), true);
    slider_row("Volume", espix_audio_get_volume(), true, master_changed);
    slider_row("Device volume", sv, sv >= 0, device_changed);

    group_label("Output device");
    if (ns == 0) {
        note("None registered.");
    }
    for (size_t i = 0; i < ns; i++) {
        const bool conn = sinks[i]->connected == NULL || sinks[i]->connected();
        lv_obj_t  *d    = row();
        theme_item(d);
        lv_obj_set_clickable(d, true);
        if (sinks[i] == cur) {
            lv_obj_add_state(d, LV_STATE_CHECKED);
        }
        lv_obj_add_event_cb(d, sink_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *n = lv_label_create(d);
        lv_label_set_text(n, sinks[i]->label != NULL ? sinks[i]->label : sinks[i]->name);
        lv_obj_set_flex_grow(n, 1);
        lv_obj_t *st = lv_label_create(d);
        lv_label_set_text(st, conn ? "connected" : "not connected");
    }
    lv_obj_t *r = row();
    button(r, "Stop", audio_action, 0, true);
    button(r, "Test left / right", audio_action, 1, true);
}

/* ------------------------------------------------------------------ */
/* The window                                                          */
/* ------------------------------------------------------------------ */

static void rebuild(void *arg)
{
    (void)arg;
    if (s_win == NULL) {
        return;
    }
    const int32_t y = lv_obj_get_scroll_y(s_pane);

    s_playback = NULL;
    lv_obj_clean(s_pane);
    for (int i = 0; i < SEC_COUNT; i++) {
        if (i == (int)s_sec) {
            lv_obj_add_state(s_nav[i], LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_nav[i], LV_STATE_CHECKED);
        }
    }
    switch (s_sec) {
    case SEC_SCREEN:    build_screen(); break;
    case SEC_NETWORK:   build_network(); break;
    case SEC_BLUETOOTH: build_bluetooth(); break;
    case SEC_AUDIO:     build_audio(); break;
    default:            break;
    }
    lv_obj_update_layout(s_pane);
    lv_obj_scroll_to_y(s_pane, y, LV_ANIM_OFF);
}

/* Rebuilding deletes the widgets, so it never happens inside one of their events. */
static void rebuild_soon(void)
{
    lv_async_call_cancel(rebuild, NULL);
    lv_async_call(rebuild, NULL);
}

static void go_section(section_t s)
{
    s_sec = s;
    lv_obj_scroll_to_y(s_pane, 0, LV_ANIM_OFF);
    refresh();
    rebuild_soon();
}

static void nav_clicked(lv_event_t *e)
{
    go_section((section_t)(intptr_t)lv_event_get_user_data(e));
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    if (s_playback != NULL && strcmp(lv_label_get_text(s_playback), espix_audio_state()) != 0) {
        lv_label_set_text(s_playback, espix_audio_state());
    }
}

static bool settings_key(desk_win_t *w, uint32_t ks, bool down, void *ctx)
{
    (void)w;
    (void)ctx;
    if (ks != 0xFF52 && ks != 0xFF54) {
        return false;
    }
    if (down) {
        go_section((section_t)((s_sec + (ks == 0xFF54 ? 1 : SEC_COUNT - 1)) % SEC_COUNT));
    }
    return true;
}

static void settings_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    lv_async_call_cancel(rebuild, NULL);
    if (s_tick != NULL) {
        lv_timer_delete(s_tick);
        s_tick = NULL;
    }
    if (s_revert != NULL) {
        lv_timer_delete(s_revert);
        s_revert = NULL;
    }
    s_left     = 0;
    s_choose   = -1;
    s_playback = NULL;
    s_win      = NULL;
}

static const desk_win_ops_t s_ops = { .key = settings_key, .close = settings_close };

void settings_open(const char *path)
{
    (void)path;
    if (s_win != NULL) {
        desk_win_present(s_win);
        return;
    }
    s_win = desk_win_new("Settings", 600, 440, &s_ops, NULL);
    if (s_win == NULL) {
        return;
    }
    lv_obj_t *c = desk_win_content(s_win);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);

    lv_obj_t *nav = lv_obj_create(c);
    lv_obj_remove_style_all(nav);
    lv_obj_set_size(nav, NAV_W, LV_PCT(100));
    lv_obj_set_style_bg_opa(nav, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(nav, lv_color_hex(0x17191E), 0);
    lv_obj_set_style_pad_all(nav, 6, 0);
    lv_obj_set_style_pad_row(nav, 2, 0);
    lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_COLUMN);
    for (int i = 0; i < SEC_COUNT; i++) {
        lv_obj_t *r = lv_obj_create(nav);
        lv_obj_remove_style_all(r);
        theme_item(r);
        lv_obj_set_size(r, LV_PCT(100), 30);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(r, 8, 0);
        lv_obj_set_clickable(r, true);
        lv_obj_add_event_cb(r, nav_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        theme_icon(r, s_sec_icons[i], 16);
        lv_obj_t *l = lv_label_create(r);
        lv_label_set_text(l, s_sec_names[i]);
        s_nav[i] = r;
    }

    s_pane = lv_obj_create(c);
    lv_obj_remove_style_all(s_pane);
    lv_obj_add_style(s_pane, theme_style_scrollbar(), LV_PART_SCROLLBAR);
    lv_obj_set_height(s_pane, LV_PCT(100));
    lv_obj_set_flex_grow(s_pane, 1);
    lv_obj_set_style_pad_all(s_pane, 14, 0);
    lv_obj_set_style_pad_right(s_pane, 20, 0);
    lv_obj_set_style_pad_row(s_pane, 4, 0);
    lv_obj_set_flex_flow(s_pane, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_pane, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_pane, LV_SCROLLBAR_MODE_AUTO);

    s_tick   = lv_timer_create(tick_cb, 250, NULL);
    s_revert = lv_timer_create(revert_cb, 1000, NULL);
    lv_timer_pause(s_revert);
    refresh();
    rebuild(NULL);
}
