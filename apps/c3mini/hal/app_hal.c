/*
 * espix's board layer for the esp32-c3-mini UI: its SDL2 simulator layer (hal/sdl2/app_hal.cpp,
 * Copyright (c) fbiego, MIT) with the window, mouse and keyboard replaced by espix's LVGL
 * driver (user/lvgl/lv_espix.h). Everything the UI asks of the hardware -- the phone link,
 * sensors, the battery -- answers with the simulator's canned data, as on a PC.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "app_hal.h"
#include "lv_espix.h"
#include "ui/ui.h"

struct Notification {
    int         icon;
    const char *app;
    const char *time;
    const char *message;
};

struct Weather {
    int icon, day, temp, high, low;
};

struct HourlyForecast {
    int day, hour, icon, temp, uv, humidity, wind;
};

void update_faces(void);
void setupContacts(void);
void setupWeather(void);

static struct Notification notifications[10] = {
    {0xC0, "Chronos", "10:27", "Chronos v3.7.5 is live! Enjoy enhanced notifications for finding your watch and viewing activity status, plus more."},
    {0x08, "Skype", "09:30", "Hey there! Just reminding you about our meeting at 10:00 AM."},
    {0x10, "Facebook", "14:20", "You've got 3 new friend requests. Check them out now!"},
    {0x18, "Telegram", "16:45", "New message from John: 'Hey, have you seen the latest news?'"},
    {0x11, "Messenger", "19:10", "Sarah sent you a photo. Tap to view it!"},
    {0x12, "Instagram", "11:55", "Your post got 50 likes! Keep up the good work."},
    {0x13, "Weibo", "07:30", "Trending topic: #TravelTuesday. Share your latest adventures!"},
    {0x09, "Wechat", "22:15", "New message from Mom: 'Don't forget to buy milk on your way home!'"},
    {0x0F, "Twitter", "18:00", "Breaking news: SpaceX launches its latest satellite into orbit."},
    {0x07, "Tencent", "13:40", "Your gaming buddy is online. Ready for a match?"},
};

static struct Weather weather[7] = {
    {0, 0, 21, 22, 18}, {4, 1, 25, 26, 24}, {5, 2, 23, 24, 17}, {2, 3, 20, 23, 12},
    {0, 4, 27, 27, 23}, {3, 5, 22, 25, 18}, {2, 6, 24, 26, 19},
};

static struct HourlyForecast hourly[24] = {
    {1, 0, 0, 25, 5, 70, 15}, {1, 1, 1, 23, 4, 65, 10}, {1, 2, 3, 20, 2, 85, 12},
    {1, 3, 0, 21, 1, 75, 14}, {1, 4, 4, 19, 0, 90, 8},  {1, 5, 1, 22, 3, 60, 20},
    {1, 6, 0, 26, 6, 50, 18}, {1, 7, 1, 28, 7, 45, 22}, {1, 8, 2, 16, 1, 85, 5},
    {1, 9, 6, 30, 8, 35, 25}, {1, 10, 0, 32, 9, 40, 30}, {1, 11, 5, 27, 4, 65, 18},
    {1, 12, 7, 35, 10, 20, 12}, {1, 13, 1, 34, 9, 25, 28}, {1, 14, 4, 29, 8, 50, 24},
    {1, 15, 3, 22, 6, 85, 14}, {1, 16, 0, 25, 5, 70, 19}, {1, 17, 1, 26, 5, 65, 20},
    {1, 18, 6, 30, 7, 45, 17}, {1, 19, 0, 24, 4, 75, 22}, {1, 20, 7, 28, 3, 80, 10},
    {1, 21, 4, 22, 1, 85, 12}, {1, 22, 3, 20, 2, 90, 16}, {1, 23, 0, 18, 0, 95, 8},
};

static const char *daysWk[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

void onLoadHome(lv_event_t *e) {}
void onClickAlert(lv_event_t *e) {}
void onForecastOpen(lv_event_t *e) {}
void onWeatherLoad(lv_event_t *e) { setupWeather(); }
void onNotificationsOpen(lv_event_t *e) {}
void onBrightnessChange(lv_event_t *e) {}
void onScrollMode(lv_event_t *e) {}
void onTimeoutChange(lv_event_t *e) {}
void onRotateChange(lv_event_t *e) {}
void onBatteryChange(lv_event_t *e) {}

void onMusicPlay(lv_event_t *e)
{
    showError("Error", "This is a test error message\nClick the button below to close this window");
}

void onMusicPrevious(lv_event_t *e)
{
    lv_label_set_text(ui_callName, "World");
    lv_screen_load_anim(ui_callScreen, LV_SCR_LOAD_ANIM_FADE_IN, 500, 0, false);
}

void onMusicNext(lv_event_t *e)
{
    lv_label_set_text(ui_cameraLabel, "Click capture to close to close");
    lv_screen_load_anim(ui_cameraScreen, LV_SCR_LOAD_ANIM_FADE_IN, 500, 0, false);
}

void onStartSearch(lv_event_t *e) {}
void onEndSearch(lv_event_t *e) {}

void onVolumeUp(lv_event_t *e)
{
    clearContactList();
    setupContacts();
}

void onVolumeDown(lv_event_t *e) { setNoContacts(); }
void onAutoNavigation(lv_event_t *e) {}
void onAlertState(lv_event_t *e) {}
void on_alert_state_change(int32_t states) {}
void onNavState(lv_event_t *e) {}
void onExtremePowerSave(lv_event_t *e) {}
void onLanguageChange(lv_event_t *e) {}
void onWatchfaceChange(lv_event_t *e) {}
void onFaceSelected(lv_event_t *e) {}
void on_watchface_list_open(void) {}
void onCustomFaceSelected(int pathIndex) {}
void onRTWState(bool state) {}
void savePrefInt(const char *key, int value) {}
int  getPrefInt(const char *key, int def_value) { return def_value; }
void toneOut(int pitch, int duration) {}
void onGameOpened(void) {}
void onGameClosed(void) {}
bool loadCustomFace(const char *file) { return true; }

void onMessageClick(lv_event_t *e)
{
    intptr_t index = (intptr_t)lv_event_get_user_data(e) % 10;

    lv_label_set_text(ui_messageTime, notifications[index].time);
    lv_label_set_text(ui_messageContent, notifications[index].message);
    setNotificationIcon(ui_messageIcon, notifications[index].icon);
    lv_obj_scroll_to_y(ui_messagePanel, 0, LV_ANIM_ON);
    lv_obj_add_flag(ui_messageList, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(ui_messagePanel, LV_OBJ_FLAG_HIDDEN);
}

void onCaptureClick(lv_event_t *e)
{
    lv_screen_load_anim(ui_home, LV_SCR_LOAD_ANIM_FADE_IN, 500, 0, false);
}

void addFaceList(lv_obj_t *parent, Face face) {}
void timerEnded(int x) {}
void simonTone(int type, int pitch) {}

void setupWeather(void)
{
    lv_obj_remove_flag(ui_weatherPanel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_forecastList, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(ui_weatherCity, "Nairobi");
    lv_label_set_text(ui_weatherUpdateTime, "Updated at\n10:47");
    lv_label_set_text_fmt(ui_weatherCurrentTemp, "%d°C", weather[0].temp);
    setWeatherIcon(ui_weatherCurrentIcon, weather[0].icon, true);
    lv_label_set_text_fmt(ui_weatherTemp, "%d°C", weather[0].temp);
    setWeatherIcon(ui_weatherIcon, weather[0].icon, true);

    lv_obj_clean(ui_forecastList);
    for (int i = 0; i < 7; i++) {
        addForecast(weather[i].day, weather[i].temp, weather[i].icon);
    }
    lv_obj_clean(ui_hourlyList);
    addHourlyWeather(0, 1, 0, 0, 0, 0, true);
    for (int h = 0; h < 24; h++) {
        addHourlyWeather(hourly[h].hour, hourly[h].icon, hourly[h].temp, hourly[h].humidity,
                         hourly[h].wind, hourly[h].uv, false);
    }
}

static void setupNotifications(void)
{
    lv_obj_clean(ui_messageList);
    for (int i = 0; i < 10; i++) {
        addNotificationList(notifications[i].icon, notifications[i].message, i);
    }
    lv_obj_scroll_to_y(ui_messageList, 1, LV_ANIM_ON);
    lv_obj_remove_flag(ui_messageList, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_messagePanel, LV_OBJ_FLAG_HIDDEN);
}

static void setupFiles(void)
{
    addListDir("watchface");
    addListDir("extracted");
    addListDir("bluetooth");
    addListFile("kenya.bin", 152453);
    addListFile("kenya.wf", 453);
    addListFile("list.txt", 2453);
    lv_obj_scroll_to_y(ui_fileManagerPanel, 1, LV_ANIM_ON);
}

void setupContacts(void)
{
    clearContactList();
    for (int i = 0; i < 8; i++) {
        addContact("fbiego Chronos", "1234567890", i == 2);
    }
}

void contacts_app_launched(void) { setupContacts(); }

void calendar_app_launched(void)
{
    const time_t now = time(NULL);
    const struct tm *t = localtime(&now);

    calendar_set_today(1900 + t->tm_year, 1 + t->tm_mon, t->tm_mday);
}

int32_t read_encoder_position(void) { return 0; }

void update_faces(void)
{
    const time_t now = time(NULL);
    const struct tm *t = localtime(&now);

    ui_update_watchfaces(t->tm_sec, t->tm_min, t->tm_hour, true, t->tm_hour < 12, t->tm_mday,
                         1 + t->tm_mon, 1900 + t->tm_year, t->tm_wday,
                         22, 1, 75, true, false, false, 2735, 17, 348, 76, 97);
}

/* What the SDL layer did after each lv_timer_handler(): the clock, the faces, the games. */
static void tick_cb(lv_timer_t *timer)
{
    LV_UNUSED(timer);
    if (ui_home == ui_clockScreen) {
        const time_t now = time(NULL);
        const struct tm *t = localtime(&now);

        lv_label_set_text_fmt(ui_hourLabel, "%02d", t->tm_hour);
        lv_label_set_text_fmt(ui_dayLabel, "%s", daysWk[t->tm_wday]);
        lv_label_set_text_fmt(ui_minuteLabel, "%02d", t->tm_min);
        lv_label_set_text_fmt(ui_dateLabel, "%02d\n%s", t->tm_mday, months[t->tm_mon]);
        lv_label_set_text(ui_amPmLabel, "");
    } else {
        update_faces();
    }
    ui_games_update();
}

static volatile sig_atomic_t s_stop;

static void on_signal(int sig)
{
    (void)sig;
    s_stop = 1;
}

void hal_setup(void)
{
    lv_init();
    /* The display's smallest mode: the 240x240 watch, centred; a window that size too, as the
     * watch's screens are laid out for it. */
    lv_display_t *d = lv_espix_window_create(NULL, 320, 240, LV_ESPIX_FIXED);
    if (d == NULL) {
        fprintf(stderr, "c3mini: no screen to draw on ('vnc start' first?)\n");
        exit(1);
    }
    lv_espix_pointer_create(d);
    lv_espix_keypad_create(d);

    ui_init();
    setupNotifications();
    setupFiles();
    setupContacts();
    circular = true;

    lv_obj_scroll_to_y(ui_settingsList, 1, LV_ANIM_ON);
    lv_obj_scroll_to_y(ui_appList, 1, LV_ANIM_ON);
    lv_obj_scroll_to_y(ui_appInfoPanel, 1, LV_ANIM_ON);
    lv_obj_scroll_to_y(ui_gameList, 1, LV_ANIM_ON);
    lv_obj_add_state(ui_Switch2, LV_STATE_CHECKED);
    set_alert_states(3);
    lv_label_set_text_fmt(ui_aboutText, "%s\nespix\nA1:B2:C3:D4:E5:F6", ui_info_text);

    const time_t now = time(NULL);
    const struct tm *t = localtime(&now);

    ui_update_seconds(t->tm_sec);
    lv_rand_set_seed(t->tm_sec);
    ui_setup();
    lv_timer_create(tick_cb, 20, NULL);
}

void hal_loop(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    lv_espix_run(&s_stop);
    lv_deinit();
}

int main(void)
{
    hal_setup();
    hal_loop();
    return 0;
}
