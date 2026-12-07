/*
 * lvtest: LVGL from the shared library, with no screen: a label drawn into memory and its
 * pixels counted, as the suite's proof that the library draws for the app that links it.
 *
 *   lvtest draw          draw, and say how many pixels the text took and LVGL's version
 *   lvtest hold <secs>   draw, then keep the library mapped that long
 *   lvtest dl            the objects loaded, liblvgl's base among them (the S31's)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lvgl.h"

#if ESPIX_UMODE_APP
#include <link.h>
#endif

#define W 160
#define H 48

static uint16_t s_fb[W * H];

static uint32_t tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void flush_cb(lv_display_t *d, const lv_area_t *area, uint8_t *px)
{
    (void)area;
    (void)px;
    lv_display_flush_ready(d);
}

/* Black, then white text: the pixels that are not black are the text's. */
static int draw(void)
{
    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_display_t *const d = lv_display_create(W, H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(d, s_fb, NULL, sizeof(s_fb), LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(d, flush_cb);
    lv_obj_t *const scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_t *const label = lv_label_create(scr);
    lv_label_set_text(label, "espix");
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_26, 0);
    lv_obj_center(label);
    lv_refr_now(d);
    int lit = 0;
    for (int i = 0; i < W * H; i++) {
        lit += s_fb[i] != 0;
    }
    printf("lvtest: LVGL %d.%d.%d drew %d pixels of text\n", lv_version_major(), lv_version_minor(),
           lv_version_patch(), lit);
    fflush(stdout);
    return lit;
}

#if ESPIX_UMODE_APP
static int print_obj(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    printf("lvtest: %s at 0x%08lx\n", info->dlpi_name[0] ? info->dlpi_name : "the executable",
           (unsigned long)info->dlpi_addr);
    return 0;
}
#endif

int main(int argc, char **argv)
{
    const char *cmd = (argc > 1) ? argv[1] : "draw";
#if ESPIX_UMODE_APP
    if (strcmp(cmd, "dl") == 0) {
        return dl_iterate_phdr(print_obj, NULL);
    }
#endif
    if (strcmp(cmd, "draw") == 0 || (strcmp(cmd, "hold") == 0 && argc > 2)) {
        const int lit = draw();
        if (strcmp(cmd, "hold") == 0) {
            sleep((unsigned)atoi(argv[2]));
        }
        lv_deinit();
        return (lit > 0) ? 0 : 1;
    }
    fprintf(stderr, "usage: lvtest draw | hold <secs> | dl\n");
    return 2;
}
