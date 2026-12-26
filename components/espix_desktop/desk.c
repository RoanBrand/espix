/*
 * The desktop's task, its lock, and its life as the screen's owner.
 *
 * One task owns the desktop: input, timers and work posted from elsewhere are messages to
 * it, and after each batch of them LVGL draws what changed and the compositor puts it on
 * the canvas. Posting never blocks, so a viewer's task is never held up by the desktop.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_timer.h"

#include "espix_appdata.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_task.h"

#include "desk.h"

#define TAG "desktop"

#define QUEUE_LEN   64
#define BATCH_MAX   32
#define IDLE_MS     1000
#define SYNC_WAIT_MS 5000

typedef enum {
    MSG_INPUT,          /* an input event, carried whole */
    MSG_POINTER,        /* the newest absolute pointer event is in the slot */
    MSG_CALL,           /* fn(arg) */
    MSG_WAKE,           /* nothing: composite what is pending */
} msg_kind_t;

typedef struct {
    msg_kind_t kind;
    union {
        espix_input_event_t ev;
        struct {
            espix_desktop_fn_t fn;
            void              *arg;
        } call;
    } u;
} desk_msg_t;

static SemaphoreHandle_t s_lock;
static bool              s_yield;       /* draw before the next message */
static SemaphoreHandle_t s_post_lock;
static QueueHandle_t     s_q;
static TaskHandle_t      s_task;
static bool              s_up;

/* Motion coalesces into the queued MSG_POINTER while it is the newest message. */
static espix_input_event_t s_ptr_slot;
static bool                s_ptr_full;
static uint32_t            s_posted;
static uint32_t            s_ptr_seq;
static uint32_t            s_dropped;

static const espix_screen_t s_screen;

/* ------------------------------------------------------------------ */
/* Lock and helpers                                                    */
/* ------------------------------------------------------------------ */

void desk_lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    }
}

void desk_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGiveRecursive(s_lock);
    }
}

bool desk_on_screen(void)
{
    return s_up && espix_display_owns(&s_screen);
}

bool desk_is_task(void)
{
    return s_task != NULL && xTaskGetCurrentTaskHandle() == s_task;
}

int desk_canvas_w(void)
{
    espix_canvas_t *c = espix_display_canvas();
    return (c != NULL) ? espix_canvas_width(c) : 0;
}

int desk_canvas_h(void)
{
    espix_canvas_t *c = espix_display_canvas();
    return (c != NULL) ? espix_canvas_height(c) : 0;
}

/* ------------------------------------------------------------------ */
/* Posting                                                             */
/* ------------------------------------------------------------------ */

static bool post(const desk_msg_t *m)
{
    if (s_q == NULL || s_post_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_post_lock, portMAX_DELAY);
    const bool ok = xQueueSend(s_q, m, 0) == pdTRUE;
    if (ok) {
        s_posted++;
    } else {
        s_dropped++;
    }
    xSemaphoreGive(s_post_lock);
    return ok;
}

bool espix_desktop_post(espix_desktop_fn_t fn, void *arg)
{
    if (fn == NULL) {
        return false;
    }
    const desk_msg_t m = { .kind = MSG_CALL, .u.call = { fn, arg } };
    return post(&m);
}

void desk_yield(void)
{
    s_yield = true;
}

void desk_wake(void)
{
    if (desk_is_task()) {
        return;
    }
    const desk_msg_t m = { .kind = MSG_WAKE };
    (void)post(&m);
}

static void post_pointer(const espix_input_event_t *ev)
{
    if (s_q == NULL || s_post_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_post_lock, portMAX_DELAY);
    if (s_ptr_full && s_ptr_seq == s_posted && s_ptr_slot.buttons == ev->buttons) {
        s_ptr_slot = *ev;
        xSemaphoreGive(s_post_lock);
        return;
    }
    desk_msg_t m;
    if (!s_ptr_full) {
        s_ptr_slot = *ev;
        m.kind     = MSG_POINTER;
    } else {
        m.kind = MSG_INPUT;
        m.u.ev = *ev;
    }
    if (xQueueSend(s_q, &m, 0) == pdTRUE) {
        s_posted++;
        if (m.kind == MSG_POINTER) {
            s_ptr_full = true;
            s_ptr_seq  = s_posted;
        }
    } else {
        s_dropped++;
    }
    xSemaphoreGive(s_post_lock);
}

/* fn(arg) on the desktop's task, waited for; directly when already on it. */
typedef struct {
    espix_desktop_fn_t fn;
    void              *arg;
    SemaphoreHandle_t  done;
} sync_call_t;

static void sync_trampoline(void *arg)
{
    sync_call_t *c = arg;

    c->fn(c->arg);
    xSemaphoreGive(c->done);
}

bool desk_run_sync(espix_desktop_fn_t fn, void *arg)
{
    if (desk_is_task()) {
        fn(arg);
        return true;
    }
    sync_call_t c = { fn, arg, xSemaphoreCreateBinary() };
    if (c.done == NULL) {
        return false;
    }
    bool ok = espix_desktop_post(sync_trampoline, &c);
    if (ok && xSemaphoreTake(c.done, pdMS_TO_TICKS(SYNC_WAIT_MS)) != pdTRUE) {
        /* Still queued, or still running: it holds &c, so wait it out rather than free it. */
        espix_klog(ESPIX_KLOG_WARN, TAG, "the desktop task is slow to answer");
        xSemaphoreTake(c.done, portMAX_DELAY);
    }
    vSemaphoreDelete(c.done);
    return ok;
}

/* ------------------------------------------------------------------ */
/* The task                                                            */
/* ------------------------------------------------------------------ */

static void handle(desk_msg_t *m)
{
    if (m->kind == MSG_POINTER) {
        xSemaphoreTake(s_post_lock, portMAX_DELAY);
        m->u.ev    = s_ptr_slot;
        s_ptr_full = false;
        xSemaphoreGive(s_post_lock);
    }
    desk_lock();
    switch (m->kind) {
    case MSG_INPUT:
    case MSG_POINTER:
        if (desk_on_screen()) {
            input_event(&m->u.ev);
        }
        break;
    case MSG_CALL:
        m->u.call.fn(m->u.call.arg);
        break;
    case MSG_WAKE:
        break;
    }
    desk_unlock();
}

/* Where a busy desktop's time goes, logged every two seconds (log desktop debug). */
static struct {
    int64_t  since;
    uint32_t loops;
    int64_t  msg_us, draw_us, comp_us;
} s_stat;

static void stat_note(int64_t t0, int64_t t1, int64_t t2, int64_t t3)
{
    s_stat.loops++;
    s_stat.msg_us  += t1 - t0;
    s_stat.draw_us += t2 - t1;
    s_stat.comp_us += t3 - t2;
    if (t3 - s_stat.since < 2000000) {
        return;
    }
    if (s_stat.draw_us + s_stat.comp_us + s_stat.msg_us > 100000) {
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "%u turns in %lld ms: messages %lld ms, drawing %lld ms, composing %lld ms",
                   (unsigned)s_stat.loops, (long long)((t3 - s_stat.since) / 1000),
                   (long long)(s_stat.msg_us / 1000), (long long)(s_stat.draw_us / 1000),
                   (long long)(s_stat.comp_us / 1000));
    }
    s_stat = (typeof(s_stat)){ .since = t3 };
}

static void desk_task(void *arg)
{
    (void)arg;
    uint32_t next_ms = IDLE_MS;

    for (;;) {
        desk_msg_t m;
        TickType_t wait = comp_pending() ? 0 : pdMS_TO_TICKS(next_ms > IDLE_MS ? IDLE_MS : next_ms);

        if (wait == 0 && next_ms > 0 && !comp_pending()) {
            wait = 1;                   /* a few ms is a tick, not a spin */
        }

        const bool    got = xQueueReceive(s_q, &m, wait) == pdTRUE;
        const int64_t t0  = esp_timer_get_time();
        if (got) {
            s_yield = false;
            handle(&m);
            for (int i = 1; i < BATCH_MAX && !s_yield && xQueueReceive(s_q, &m, 0) == pdTRUE; i++) {
                handle(&m);
            }
        }
        const int64_t t1 = esp_timer_get_time();
        int64_t       t2 = t1;
        desk_lock();
        if (s_up) {
            next_ms = espix_lvgl_run();
            t2      = esp_timer_get_time();
            const uint32_t drag_ms = comp_drag_tick();
            next_ms = (drag_ms < next_ms) ? drag_ms : next_ms;
            appwin_turn();
            comp_flush();
            appwin_flushed();
        } else {
            next_ms = IDLE_MS;
        }
        desk_unlock();
        stat_note(t0, t1, t2, esp_timer_get_time());
    }
}

static bool task_start(void)
{
    if (s_task != NULL) {
        return true;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (s_post_lock == NULL) {
        s_post_lock = xSemaphoreCreateMutex();
    }
    if (s_q == NULL) {
        s_q = xQueueCreate(QUEUE_LEN, sizeof(desk_msg_t));
    }
    if (s_lock == NULL || s_post_lock == NULL || s_q == NULL) {
        return false;
    }
    /* Above the VNC task, so input lands before the next update. */
    return espix_kthread_start(&(const espix_kthread_t){
               .name = "espix:desktop", .fn = desk_task, .stack = 12288,
               .priority = 5, .core = tskNO_AFFINITY }, &s_task) == ESP_OK
           && s_task != NULL;
}

/* ------------------------------------------------------------------ */
/* The screen's owner                                                  */
/* ------------------------------------------------------------------ */

/* In the poster's context (a viewer's or a keyboard's task): queue and return. */
static void screen_input(void *ctx, const espix_input_event_t *ev)
{
    (void)ctx;
    if (ev->kind == ESPIX_INPUT_POINTER) {
        post_pointer(ev);
        return;
    }
    const desk_msg_t m = { .kind = MSG_INPUT, .u.ev = *ev };
    (void)post(&m);
}

static void repaint_call(void *arg)
{
    (void)arg;
    comp_repaint();
}

static void screen_repaint(void *ctx)
{
    (void)ctx;
    (void)espix_desktop_post(repaint_call, NULL);
}

static void resized_call(void *arg)
{
    (void)arg;
    if (!s_up) {
        return;
    }
    shell_resized();
    desk_win_canvas_resized();
    comp_resized();
}

static void screen_resized(void *ctx)
{
    (void)ctx;
    (void)espix_desktop_post(resized_call, NULL);
}

static const espix_screen_t s_screen = {
    .name     = "desktop",
    .input    = screen_input,
    .repaint  = screen_repaint,
    .resized  = screen_resized,
    .lossless = true,
};

static void start_call(void *arg)
{
    esp_err_t *err = arg;

    if (!s_up) {
        espix_lvgl_init();
        theme_init();
        s_up = true;
        if (!shell_start()) {
            shell_stop();
            comp_reset();
            s_up = false;
            *err = ESP_ERR_NO_MEM;
            return;
        }
    }
    input_reset();
    *err = espix_display_claim(&s_screen);
    comp_repaint();
    appwin_start();
}

esp_err_t espix_desktop_start(void)
{
    if (espix_display_canvas() == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!task_start()) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no desktop task");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_FAIL;
    return desk_run_sync(start_call, &err) ? err : ESP_ERR_TIMEOUT;
}

static void stop_call(void *arg)
{
    (void)arg;
    if (!s_up) {
        return;
    }
    appwin_stop();
    espix_display_release(&s_screen);
    desk_win_close_all();
    shell_stop();
    comp_reset();
    input_reset();
    s_up = false;
    /* What closing left for later goes now, while LVGL can still run it; then LVGL itself. */
    (void)espix_lvgl_run();
    theme_stop();
    espix_lvgl_deinit();
}

void espix_desktop_stop(void)
{
    if (s_task != NULL) {
        (void)desk_run_sync(stop_call, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Opening things                                                      */
/* ------------------------------------------------------------------ */

static void open_call(void *arg)
{
    char *what = arg;

    if (desk_on_screen()) {
        const desk_app_t *app = apps_find(what);

        struct stat st;

        if (app != NULL) {
            app->open(NULL);
        } else if (stat(what, &st) == 0 && S_ISDIR(st.st_mode)) {
            files_open(what);
        } else if (!apps_open_file(what)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: nothing opens it", what);
        }
    }
    free(what);
}

bool espix_desktop_open(const char *what)
{
    char *copy = (what != NULL) ? strdup(what) : NULL;

    if (copy == NULL || !s_up) {
        free(copy);
        return false;
    }
    if (!espix_desktop_post(open_call, copy)) {
        free(copy);
        return false;
    }
    return true;
}

typedef struct {
    char  *out;
    size_t len;
    size_t n;
} describe_t;

static void describe_call(void *arg)
{
    describe_t *d = arg;
    size_t      n = 0;

    if (!desk_on_screen()) {
        d->n = 0;
        return;
    }
    for (desk_win_t *w = desk_win_first(); w != NULL && n < d->len; w = desk_win_next(w)) {
        const espix_rect_t r = desk_win_rect(w);

        n += (size_t)snprintf(d->out + n, d->len - n, "window \"%s\" %d,%d %dx%d%s%s%s%s\n",
                              desk_win_title(w), r.x, r.y, r.w, r.h,
                              w == desk_win_focused() ? " focused" : "",
                              desk_win_hidden(w) ? " minimised" : "",
                              desk_win_maxed(w) ? " maximised" : "",
                              desk_win_fullscreen(w) ? " fullscreen" : "");
    }
    if (n < d->len) {
        n += shell_describe(d->out + n, d->len - n);
    }
    d->n = (n < d->len) ? n : d->len - 1;
}

size_t espix_desktop_describe(char *out, size_t len)
{
    describe_t d = { out, len, 0 };

    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    if (s_task == NULL || !desk_run_sync(describe_call, &d)) {
        return 0;
    }
    return d.n;
}

/* ------------------------------------------------------------------ */
/* What a window costs to draw                                         */
/* ------------------------------------------------------------------ */

#define BENCH_ROUNDS     5
#define BENCH_PART_BYTES 16384
#define BENCH_WIN_MAX    16

enum { BENCH_SW, BENCH_PPA, BENCH_PARTIAL, BENCH_MODES };

static const char *const s_bench_mode[BENCH_MODES] = { "software", "ppa", "partial" };

static bool bench_mode(int m)
{
    espix_lv_accel_set(m == BENCH_PPA);
    if (m == BENCH_PPA && !espix_lv_accel()) {
        return false;
    }
    return espix_lv_partial_set(m == BENCH_PARTIAL ? BENCH_PART_BYTES : 0);
}

/* The fastest of a few full redraws, after one to warm the caches. */
static uint32_t bench_redraw(lv_display_t *d)
{
    uint32_t best = UINT32_MAX;

    for (int i = 0; i <= BENCH_ROUNDS; i++) {
        lv_obj_invalidate(lv_display_get_screen_active(d));
        const int64_t t0 = esp_timer_get_time();
        lv_refr_now(d);
        const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        if (i > 0 && us < best) {
            best = us;
        }
    }
    return best;
}

static void bench_call(void *arg)
{
    describe_t *d = arg;
    size_t      n = 0;
    uint32_t    us[BENCH_MODES][BENCH_WIN_MAX];
    bool        ran[BENCH_MODES] = { false };
    int         nw = 0;

    if (!desk_on_screen()) {
        return;
    }
    for (int m = 0; m < BENCH_MODES; m++) {
        if (!bench_mode(m)) {
            continue;
        }
        ran[m] = true;
        nw     = 0;
        for (desk_win_t *w = desk_win_first(); w != NULL && nw < BENCH_WIN_MAX; w = desk_win_next(w)) {
            if (!desk_win_hidden(w)) {
                us[m][nw++] = bench_redraw(desk_win_display(w));
            }
        }
    }
    if (!bench_mode(BENCH_PPA)) {
        (void)bench_mode(BENCH_SW);
    }

    int i = 0;
    for (desk_win_t *w = desk_win_first(); w != NULL && i < nw && n < d->len; w = desk_win_next(w)) {
        if (desk_win_hidden(w)) {
            continue;
        }
        const espix_rect_t r = desk_win_rect(w);

        n += (size_t)snprintf(d->out + n, d->len - n, "redraw \"%s\" %dx%d:", desk_win_title(w), r.w, r.h);
        for (int m = 0; m < BENCH_MODES && n < d->len; m++) {
            if (ran[m]) {
                n += (size_t)snprintf(d->out + n, d->len - n, " %s %u.%02u ms", s_bench_mode[m],
                                      (unsigned)(us[m][i] / 1000), (unsigned)(us[m][i] % 1000 / 10));
            }
        }
        if (n < d->len) {
            n += (size_t)snprintf(d->out + n, d->len - n, "\n");
        }
        i++;
    }
    d->n = (n < d->len) ? n : d->len - 1;
}

/* Everything drawn again from what it shows: what incremental drawing must already agree with. */
static void redraw_call(void *arg)
{
    const bool surfaces = *(bool *)arg;

    if (!desk_on_screen()) {
        return;
    }
    for (lv_display_t *d = lv_display_get_next(NULL); surfaces && d != NULL; d = lv_display_get_next(d)) {
        lv_obj_invalidate(lv_display_get_screen_active(d));
        lv_obj_invalidate(lv_display_get_layer_top(d));
    }
    if (surfaces) {
        lv_refr_now(NULL);
    }
    comp_repaint();
    comp_flush();
}

bool espix_desktop_redraw(bool surfaces)
{
    return s_task != NULL && desk_run_sync(redraw_call, &surfaces);
}

size_t espix_desktop_bench(char *out, size_t len)
{
    describe_t d = { out, len, 0 };

    if (out == NULL || len == 0) {
        return 0;
    }
    out[0] = '\0';
    if (s_task == NULL || !desk_run_sync(bench_call, &d)) {
        return 0;
    }
    return d.n;
}

/* ------------------------------------------------------------------ */
/* Apps from the filesystem                                            */
/* ------------------------------------------------------------------ */

static volatile bool s_launching;

typedef struct {
    char line1[64];
    char line2[96];
    int  permille;
} progress_t;

static void progress_call(void *arg)
{
    progress_t *p = arg;

    if (desk_on_screen()) {
        shell_progress(p->line1, p->line2, p->permille);
    }
    free(p);
}

static void post_progress(const char *line1, const char *line2, int permille)
{
    progress_t *p = malloc(sizeof(*p));

    if (p == NULL) {
        return;
    }
    snprintf(p->line1, sizeof(p->line1), "%s", line1);
    snprintf(p->line2, sizeof(p->line2), "%s", line2);
    p->permille = permille;
    if (!espix_desktop_post(progress_call, p)) {
        free(p);
    }
}

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return (b != NULL) ? b + 1 : path;
}

static void appdata_progress(void *ctx, const char *path, size_t done, size_t total)
{
    (void)ctx;
    char line[96];
    int  permille = -1;

    if (total > 0) {
        permille = (int)((done * 1000) / total);
        snprintf(line, sizeof(line), "%s  %u%% of %u KiB", base_name(path),
                 (unsigned)((done * 100) / total), (unsigned)(total / 1024));
    } else if (done == 0) {
        snprintf(line, sizeof(line), "connecting...");
    } else {
        snprintf(line, sizeof(line), "%s  %u KiB", base_name(path), (unsigned)(done / 1024));
    }
    post_progress("Downloading app data", line, permille);
}

/* What the app declared it needs, fetched while the desktop can still show it. */
static void appdata_prepare(const char *path)
{
    const char          *app  = base_name(path);
    espix_appdata_info_t info = { 0 };
    const espix_appdata_status_t st = espix_appdata_ensure(app, appdata_progress, NULL, &info);

    if (st == ESPIX_APPDATA_OK) {
        return;
    }
    char line1[64], line2[96];

    switch (st) {
    case ESPIX_APPDATA_NO_ROOM:
        snprintf(line1, sizeof(line1), "%s: not enough room", base_name(info.path));
        snprintf(line2, sizeof(line2), "%u KiB free; remove one in /boot",
                 (unsigned)(info.free_now / 1024));
        break;
    case ESPIX_APPDATA_NO_NET:
        snprintf(line1, sizeof(line1), "%s: cannot fetch", base_name(info.path));
        snprintf(line2, sizeof(line2), "no network, or the host is down");
        break;
    case ESPIX_APPDATA_BAD_HASH:
        snprintf(line1, sizeof(line1), "%s: checksum mismatch", base_name(info.path));
        snprintf(line2, sizeof(line2), "what arrived was discarded");
        break;
    default:
        snprintf(line1, sizeof(line1), "%s: cannot write it", base_name(info.path));
        snprintf(line2, sizeof(line2), "%s", strerror(info.err));
        break;
    }
    espix_klog(ESPIX_KLOG_WARN, TAG, "%s: app data not available (%s)", app, line1);
    post_progress(line1, line2, -1);
    vTaskDelay(pdMS_TO_TICKS(4000));
}

/* A program that cannot be run says why on a terminal, which one started here has not. */
static void say_refused(const char *path)
{
    char line[64];
    snprintf(line, sizeof(line), "%.44s did not start", base_name(path));
    post_progress(line, "Run it in the Terminal to see why.", -1);
}

/* What a launch carries to its task: argv, its strings after it in the same block. */
typedef struct {
    bool  stop;
    int   argc;
    char *argv[];
} launch_t;

/*
 * On a task of its own: a download must not stop the desktop drawing its progress. An app that
 * needs the desktop's memory has the desktop stopped for it and started again after; any other
 * runs beside it, opening a window or taking the screen as it goes, and is watched only as it starts.
 */
static void launch_task(void *arg)
{
    launch_t   *l   = arg;
    espix_pid_t pid = ESPIX_PID_NONE;

    appdata_prepare(l->argv[0]);
    if (l->stop) {
        /* The app gets the PSRAM the desktop held, and no console shows in between. */
        espix_display_hold(true);
        espix_desktop_stop();
    }
    const esp_err_t err = espix_proc_spawn_elf(l->argv[0], l->argc, l->argv, NULL, NULL, false, &pid);
    int status = 126;
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "cannot run %s: %s", l->argv[0], esp_err_to_name(err));
    } else if (l->stop || espix_proc_wait(pid, &status, pdMS_TO_TICKS(3000)) != ESP_OK) {
        status = 0;
    }
    if (status == 126 || status == 127) {
        say_refused(l->argv[0]);
    }
    if (l->stop) {
        s_launching = false;
        if (err == ESP_OK) {
            (void)espix_proc_wait(pid, NULL, portMAX_DELAY);
        }
        espix_display_hold(false);
        if (espix_display_canvas() != NULL) {
            (void)espix_desktop_start();
        }
    }
    free(l);
}

void desk_launch(int argc, char *const argv[], bool stop)
{
    if (argc < 1) {
        return;
    }
    if (stop && s_launching) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s is already starting", argv[0]);
        return;
    }
    size_t strings = 0;
    for (int i = 0; i < argc; i++) {
        strings += strlen(argv[i]) + 1;
    }
    launch_t *l = malloc(sizeof(*l) + sizeof(char *) * (size_t)(argc + 1) + strings);
    if (l == NULL) {
        return;
    }
    char *w = (char *)&l->argv[argc + 1];
    for (int i = 0; i < argc; i++) {
        l->argv[i] = w;
        w = stpcpy(w, argv[i]) + 1;
    }
    l->argv[argc] = NULL;
    l->argc       = argc;
    l->stop       = stop;
    s_launching   = s_launching || stop;
    if (espix_kthread_start(&(const espix_kthread_t){
            .name = "espix:appstart", .fn = launch_task, .arg = l,
            .stack = 8192, .priority = 3, .core = tskNO_AFFINITY }, NULL) != ESP_OK) {
        if (stop) {
            s_launching = false;
        }
        espix_klog(ESPIX_KLOG_WARN, TAG, "no task to start %s", argv[0]);
        free(l);
    }
}
