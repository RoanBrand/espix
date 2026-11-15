/*
 * Photo: a JPEG in a window. Decoded once (the codec on the S31, TJpgDec on the S3), fitted
 * to the window -- smaller when it is too big, never bigger -- and centred on grey. The
 * window starts the picture's size, within the work area.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "espix_kernel.h"

#include "desk.h"

#define TAG "photo"

static desk_win_t      *s_win;
static lv_obj_t        *s_img;
static lv_obj_t        *s_msg;
static espix_surface_t *s_full;     /* decoded, kept for this picture */
static espix_surface_t *s_fit;      /* scaled to the window */
static lv_image_dsc_t   s_dsc;
static char             s_path[ESPIX_PATH_MAX];

static bool load(const char *path)
{
    if (s_full != NULL && strcmp(s_path, path) == 0) {
        return true;
    }
    espix_surface_free(s_full);
    s_full = NULL;

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: %s", path, strerror(errno));
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);

    uint8_t *buf = NULL;
    if (n > 4 && n < (4 << 20)) {
        buf = heap_caps_malloc((size_t)n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf != NULL && fread(buf, 1, (size_t)n, f) != (size_t)n) {
            heap_caps_free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    if (buf == NULL) {
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    s_full = espix_image_jpeg(buf, (size_t)n);
    heap_caps_free(buf);
    if (s_full == NULL) {
        return false;
    }
    strlcpy(s_path, path, sizeof(s_path));
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: %dx%d decoded in %lld ms", path, espix_surface_width(s_full),
               espix_surface_height(s_full), (long long)((esp_timer_get_time() - t0) / 1000));
    return true;
}

/* Scaled once into a surface of its own, so a redraw is a copy and not a rescale. */
static void fit(void)
{
    if (s_full == NULL || s_win == NULL) {
        return;
    }
    const espix_rect_t box = desk_win_content_rect(s_win);
    const int          iw  = espix_surface_width(s_full);
    const int          ih  = espix_surface_height(s_full);
    int                fw  = iw, fh = ih;

    if (fw > box.w || fh > box.h) {
        if ((int64_t)box.w * ih <= (int64_t)box.h * iw) {
            fw = box.w;
            fh = (int)((int64_t)ih * box.w / iw);
        } else {
            fh = box.h;
            fw = (int)((int64_t)iw * box.h / ih);
        }
    }
    fw = LV_MAX(fw, 1);
    fh = LV_MAX(fh, 1);

    espix_surface_t *next = (fw == iw && fh == ih) ? NULL : espix_surface_new(fw, fh);
    if (next != NULL) {
        (void)espix_surface_scale(next, s_full);
    }
    const espix_surface_t *show = (next != NULL) ? next : s_full;

    lv_image_set_src(s_img, NULL);
    s_dsc = (lv_image_dsc_t){
        .header = {
            .magic  = LV_IMAGE_HEADER_MAGIC,
            .cf     = LV_COLOR_FORMAT_RGB565,
            .w      = (uint32_t)espix_surface_width(show),
            .h      = (uint32_t)espix_surface_height(show),
            .stride = (uint32_t)espix_surface_width(show) * 2,
        },
        .data_size = (uint32_t)(espix_surface_width(show) * espix_surface_height(show) * 2),
        .data      = (const uint8_t *)espix_surface_pixels((espix_surface_t *)show),
    };
    lv_image_set_src(s_img, &s_dsc);
    espix_surface_free(s_fit);
    s_fit = next;
}

static void photo_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    espix_surface_free(s_fit);
    espix_surface_free(s_full);
    s_fit = s_full = NULL;
    s_path[0] = '\0';
    s_win = NULL;
}

static void photo_resized(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    fit();
}

static const desk_win_ops_t s_ops = { .close = photo_close, .resized = photo_resized };

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return (b != NULL) ? b + 1 : path;
}

void photo_open(const char *path)
{
    if (path == NULL) {
        files_open("/home/esp");
        return;
    }
    const bool got = load(path);

    if (s_win == NULL) {
        const int iw = got ? espix_surface_width(s_full) : 280;
        const int ih = got ? espix_surface_height(s_full) : 60;

        s_win = desk_win_new(base_name(path), LV_MIN(iw, desk_canvas_w() - 16),
                             LV_MIN(ih, shell_work_h() - DESK_TITLE_H - 16), &s_ops, NULL);
        if (s_win == NULL) {
            return;
        }
        lv_obj_t *c = desk_win_content(s_win);
        lv_obj_set_style_bg_color(c, lv_color_hex(0x50545A), 0);
        s_img = lv_image_create(c);
        lv_obj_center(s_img);
        s_msg = lv_label_create(c);
        lv_obj_center(s_msg);
    } else {
        desk_win_set_title(s_win, base_name(path));
    }
    if (got) {
        lv_obj_set_hidden(s_msg, true);
        lv_obj_set_hidden(s_img, false);
        fit();
    } else {
        lv_label_set_text_fmt(s_msg, "%s: not a picture this can show", base_name(path));
        lv_obj_set_hidden(s_msg, false);
        lv_obj_set_hidden(s_img, true);
    }
    desk_win_present(s_win);
}
