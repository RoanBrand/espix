/* An espix app around a SquareLine Studio export: a window of the project's size, its UI in it. */
#include <signal.h>
#include <stdio.h>

#include "lv_espix.h"
#include "ui.h"

static volatile sig_atomic_t s_stop;

static void on_signal(int sig)
{
    (void)sig;
    s_stop = 1;
}

int main(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    lv_init();
    /* FIXED: the layout is drawn for one size, so the window keeps it. */
    lv_display_t *d = lv_espix_window_create(APP_TITLE, __UI_PROJECT_HOR_RES__, __UI_PROJECT_VER_RES__,
                                             LV_ESPIX_FIXED);
    if (d == NULL) {
        fprintf(stderr, "%s: no screen; start the desktop or VNC first\n", APP_TITLE);
        return 1;
    }
    lv_espix_pointer_create(d);
    lv_espix_keypad_create(d);

    ui_init();
    lv_espix_run(&s_stop);
    lv_deinit();
    return 0;
}
