/*
 * Photo: a JPEG in a window. Decoded once (the codec on the S31, TJpgDec on the S3), fitted
 * to the window -- smaller when it is too big, never bigger -- and centred on grey. The
 * window starts the picture's size, within the work area.
 *
 * The picture is a compositor overlay rather than an LVGL image: it is blitted from its own
 * surface, and a viewer that takes JPEG gets the file itself when it is shown unscaled, or
 * the codec's encoding of it when it is not.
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
static lv_obj_t        *s_msg;
static espix_surface_t *s_full;     /* decoded, kept for this picture */
static espix_surface_t *s_fit;      /* scaled to the window, or NULL when shown as decoded */
static uint8_t         *s_jpg;      /* the file, for a viewer that takes it as it is */
static size_t           s_jpg_len;
static char             s_path[ESPIX_PATH_MAX];

/* The RFB task reads the picture under the canvas lock, so it changes under it too. */
static void pic_lock(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c != NULL) {
        espix_canvas_lock(c);
    }
}

static void pic_unlock(void)
{
    espix_canvas_t *c = espix_display_canvas();

    if (c != NULL) {
        espix_canvas_unlock(c);
    }
}

static void pic_drop(void)
{
    pic_lock();
    espix_surface_free(s_fit);
    espix_surface_free(s_full);
    heap_caps_free(s_jpg);
    s_fit = s_full = NULL;
    s_jpg     = NULL;
    s_jpg_len = 0;
    s_path[0] = '\0';
    pic_unlock();
}

static bool load(const char *path)
{
    if (s_full != NULL && strcmp(s_path, path) == 0) {
        return true;
    }
    pic_drop();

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
    const int64_t    t0   = esp_timer_get_time();
    espix_surface_t *full = espix_image_jpeg(buf, (size_t)n);

    if (full == NULL) {
        heap_caps_free(buf);
        return false;
    }
    pic_lock();
    s_full    = full;
    s_jpg     = buf;
    s_jpg_len = (size_t)n;
    pic_unlock();
    strlcpy(s_path, path, sizeof(s_path));
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: %dx%d decoded in %lld ms", path, espix_surface_width(s_full),
               espix_surface_height(s_full), (long long)((esp_timer_get_time() - t0) / 1000));
    return true;
}

static void pic_draw(void *ctx, espix_canvas_t *c, int x, int y, espix_rect_t clip)
{
    (void)ctx;
    espix_surface_t *show = (s_fit != NULL) ? s_fit : s_full;

    if (show != NULL) {
        espix_canvas_blit_surface_rect(c, x, y, show, (espix_rect_t){ clip.x - x, clip.y - y, clip.w, clip.h });
    }
}

/* The file itself, while it is shown as decoded; under the canvas lock. */
static size_t pic_jpeg(void *ctx, uint8_t *out, size_t cap)
{
    (void)ctx;
    if (s_fit != NULL || s_jpg == NULL) {
        return 0;
    }
    if (out == NULL) {
        return s_jpg_len;
    }
    if (s_jpg_len > cap) {
        return 0;
    }
    memcpy(out, s_jpg, s_jpg_len);
    return s_jpg_len;
}

/* Scaled once into a surface of its own, so a redraw is a copy and not a rescale. */
static void fit(void)
{
    if (s_win == NULL) {
        return;
    }
    if (s_full == NULL) {
        desk_win_set_overlay(s_win, (espix_rect_t){ 0, 0, 0, 0 }, NULL, NULL, NULL);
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
    if (next == NULL) {
        fw = iw;
        fh = ih;
    }
    pic_lock();
    espix_surface_t *old = s_fit;
    s_fit = next;
    pic_unlock();
    espix_surface_free(old);
    desk_win_set_overlay(s_win, (espix_rect_t){ (box.w - fw) / 2, (box.h - fh) / 2, fw, fh }, pic_draw,
                         pic_jpeg, NULL);
}

static void photo_close(desk_win_t *w, void *ctx)
{
    (void)w;
    (void)ctx;
    pic_drop();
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
        s_msg = lv_label_create(c);
        lv_obj_center(s_msg);
    } else {
        desk_win_set_title(s_win, base_name(path));
    }
    if (got) {
        lv_obj_set_hidden(s_msg, true);
    } else {
        pic_drop();
        lv_label_set_text_fmt(s_msg, "%s: not a picture this can show", base_name(path));
        lv_obj_set_hidden(s_msg, false);
    }
    fit();
    desk_win_present(s_win);
}
