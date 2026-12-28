/*
 * The display service: one canvas, the one who owns it at a time, its size, and the input that comes back.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_timer.h"

#include "espix_display.h"
#include "espix_fs.h"
#include "espix_kernel.h"

#define TAG "display"

/*
 * The screen size, remembered across boots.
 *
 * One key=value per line like every other espix config: /etc/display.conf with
 * width= and height=. Absent or malformed means the built-in default, so a board
 * that has never been resized reads exactly as it did before this existed, and a
 * hand-written file works too.
 */
#define DISPLAY_CONF_PATH "/etc/display.conf"

bool espix_display_size_ok(int w, int h)
{
    return w >= 320 && w <= 1920 && h >= 200 && h <= 1200;
}

static bool display_conf_read(int *w, int *h)
{
    char b[16];

    if (!espix_fs_conf_get(DISPLAY_CONF_PATH, "width", b, sizeof(b))) {
        return false;
    }
    const int rw = atoi(b);
    if (!espix_fs_conf_get(DISPLAY_CONF_PATH, "height", b, sizeof(b))) {
        return false;
    }
    const int rh = atoi(b);

    if (!espix_display_size_ok(rw, rh)) {
        return false;
    }
    *w = rw;
    *h = rh;
    return true;
}

static void display_conf_write(int w, int h)
{
    FILE *f = fopen(DISPLAY_CONF_PATH, "w");
    if (f == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "cannot write %s", DISPLAY_CONF_PATH);
        return;
    }
    fprintf(f, "# espix display configuration\n");
    fprintf(f, "width=%d\n", w);
    fprintf(f, "height=%d\n", h);
    fclose(f);
}

#define RGB565(r, g, b) \
    ((espix_px_t)((((r) & 0xF8u) << 8) | (((g) & 0xFCu) << 3) | (((b) & 0xF8u) >> 3)))

/*
 * What the canvas is cleared to when nothing owns it. Deliberately not a
 * desktop colour: the service has no opinion about what a desktop looks like,
 * and this is only what a viewer sees in the gap between one owner releasing
 * and the next claiming -- which is normally the console, and is normally
 * never seen at all.
 */
#define COL_BG RGB565(0x10, 0x12, 0x16)

/* ------------------------------------------------------------------ */
/* The service                                                         */
/* ------------------------------------------------------------------ */

static espix_canvas_t *s_canvas;
static bool            s_up;

/* The one owner of the screen, or NULL when nothing does. */
static const espix_screen_t *s_owner;

/* Who had the screen before the current owner, so giving it up puts the last one back; a release takes a screen out. */
#define ESPIX_SCREEN_PREV_MAX 4
static const espix_screen_t *s_prev[ESPIX_SCREEN_PREV_MAX];
static int                   s_prev_n;

/* The size to put back when the owner that changed it lets go. */
static int  s_mode_restore_w;
static int  s_mode_restore_h;
static bool s_mode_restore_valid;

/* Defined at the service end of this file; the owner's mode needs it here. */
static esp_err_t display_set_size(int w, int h, bool persist);

/* Put back the size an app borrowed; still pending when there is no memory for it yet. */
static void mode_restore(void)
{
    if (!s_mode_restore_valid) {
        return;
    }
    if (display_set_size(s_mode_restore_w, s_mode_restore_h, false) == ESP_OK) {
        s_mode_restore_valid = false;
        return;
    }
    espix_klog(ESPIX_KLOG_WARN, TAG, "no memory to go back to %dx%d yet; kept for later",
               s_mode_restore_w, s_mode_restore_h);
}

/*
 * A screen that wants the canvas to itself declares the size it wants. Applied
 * when it takes the canvas and put back when it gives it up, and deliberately
 * not written to /etc/display.conf -- this is the running app's mode, not the
 * user's desktop setting.
 */
static void display_owner_mode(const espix_screen_t *screen)
{
    if (s_canvas == NULL) {
        return;
    }

    const int cw = espix_canvas_width(s_canvas);
    const int ch = espix_canvas_height(s_canvas);

    if (screen->full_w <= 0 || screen->full_h <= 0) {
        /*
         * No mode of its own: give back the size an app borrowed. This is here
         * as well as in release() because an app that exits without closing its
         * gfx handle never releases anything -- and the next owner claiming is
         * what has to put the canvas right. Doom exits that way, deliberately.
         */
        if (s_mode_restore_valid) {
            espix_klog(ESPIX_KLOG_INFO, TAG,
                       "%s takes the canvas back at %dx%d", screen->name,
                       s_mode_restore_w, s_mode_restore_h);
            mode_restore();
        }
        return;
    }

    if (screen->full_w == cw && screen->full_h == ch) {
        return;
    }
    if (!espix_display_size_ok(screen->full_w, screen->full_h)) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "%s wants %dx%d, which this display will not take; staying "
                   "at %dx%d", screen->name, screen->full_w, screen->full_h,
                   cw, ch);
        return;
    }

    /*
     * The size to go back to is the one before the *first* app mode in this
     * stretch, so an app handing over to another app does not make the second
     * one's exit restore the first one's mode.
     */
    if (!s_mode_restore_valid) {
        s_mode_restore_w     = cw;
        s_mode_restore_h     = ch;
        s_mode_restore_valid = true;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "%s takes the canvas at %dx%d (was %dx%d)",
               screen->name, screen->full_w, screen->full_h, cw, ch);
    (void)display_set_size(screen->full_w, screen->full_h, false);
}

/* Pointer position; see espix_display_pointer(). */
static int s_ptr_x, s_ptr_y;

/* What a viewer gets when nothing owns the screen. */
static espix_display_default_t s_default;
static bool                    s_default_up;

/*
 * Whether a viewer is attached at all -- which is a different question from
 * whether the viewer started the default content, and conflating the two is
 * what lost the console: start a desktop from the serial console, attach a
 * viewer to it, and `desktop stop` fell back to a plain canvas rather than a
 * shell, because this viewer had never started a console.
 */
static bool                    s_viewer;

/* RFB delivers X11 keysyms; the ASCII range is its own keysym. Exported so
 * every input source and the console agree on what a key means. */
char espix_keysym_char(uint32_t ks)
{
    if (ks >= 0x20 && ks <= 0x7E) {
        return (char)ks;
    }
    switch (ks) {
    case 0xFF0D:                    /* Return */
    case 0xFF8D: return '\r';     /* KP_Enter */
    case 0xFF08: return '\b';     /* BackSpace */
    default:     return 0;
    }
}

/*
 * How many input events a second are arriving, which with the update counter at
 * the other end is what says whether a drag is queueing. See the note on the
 * queue counters in rfb.c: a smooth-then-chugging drag is a backlog, and a
 * backlog is invisible in a cost per motion.
 */
static struct {
    uint32_t n;
    int64_t  since;
} s_in_q;

void espix_display_input(const espix_input_event_t *ev)
{
    if (ev == NULL || !s_up) {
        return;
    }

    const int64_t now = esp_timer_get_time();

    s_in_q.n++;
    if (s_in_q.since == 0) {
        s_in_q.since = now;
    }
    if (now - s_in_q.since >= 1000000) {
        /*
         * DEBUG, and deliberately not a conditional INFO like the encoder's
         * queue line: there is no value here that means "something is wrong".
         * Any non-zero count is normal, so the only thing this can report is
         * volume -- a question for a profiler, not for the ring.
         */
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "queue: %u input events in the last "
                   "second", (unsigned)s_in_q.n);
        s_in_q.n     = 0;
        s_in_q.since = now;
    }

    if (ev->kind == ESPIX_INPUT_POINTER) {
        s_ptr_x = ev->x;
        s_ptr_y = ev->y;
    } else if (ev->kind == ESPIX_INPUT_MOTION) {
        s_ptr_x += ev->x;
        s_ptr_y += ev->y;
    }

    /*
     * Clamped here, because this is where the position is owned -- and because
     * a delta pushed against an edge accumulates without ever leaving it. A
     * local mouse held at the right-hand border adds to s_ptr_x for as long as
     * it is pushed; the cursor stops at the border, which is the owner's
     * clamping, and the number underneath does not.
     *
     * That number is handed out again by espix_display_pointer(), and
     * espix_input_event_t.x is 16 bits -- so a pointer event built from a
     * position that has run past 32767 wraps, and the cursor lands somewhere
     * unrelated the next time a button is pressed. Which is exactly what it
     * looked like: push the pointer into an edge, click, and it jumps.
     */
    /*
     * The canvas's size, not the build-time default. A display set to 1024x768
     * has 224 more columns than this used to allow, and they were unreachable:
     * every move re-clamped the pointer to the size the firmware was built at.
     */
    const int cw = s_canvas != NULL ? espix_canvas_width(s_canvas) : ESPIX_DISPLAY_W;
    const int ch = s_canvas != NULL ? espix_canvas_height(s_canvas) : ESPIX_DISPLAY_H;

    if (s_ptr_x < 0)      { s_ptr_x = 0; }
    if (s_ptr_y < 0)      { s_ptr_y = 0; }
    if (s_ptr_x > cw - 1) { s_ptr_x = cw - 1; }
    if (s_ptr_y > ch - 1) { s_ptr_y = ch - 1; }

    /*
     * Dispatched in the poster's context rather than through a queue of this
     * service's own. The owner is the only consumer, so a queue would buy a
     * task and a copy for nothing -- and it would make the round trip
     * asynchronous, which is exactly what the old desktop task needed a
     * priority above the RFB task to paper over.
     *
     * With no owner the event is dropped rather than given to anything. The
     * desktop used to be this service's own fallback consumer and is a client
     * now, so there is nobody here to hand it to -- and the position above has
     * already moved, which is the part the service owns.
     */
    if (s_owner != NULL) {
        s_owner->input(s_owner->ctx, ev);
    }
}

void espix_display_pointer(int *x, int *y)
{
    if (x != NULL) {
        *x = s_ptr_x;
    }
    if (y != NULL) {
        *y = s_ptr_y;
    }
}

esp_err_t espix_display_claim(const espix_screen_t *screen)
{
    if (!s_up || screen == NULL || screen->input == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /*
     * Takeover, not refusal. A new owner is what `startx` does to a console:
     * the old one is not destroyed and not consulted -- it keeps its own state
     * and simply stops being the thing that is rendered. Refusing instead made
     * "run the desktop from the console" impossible, which is the one place
     * you would most want to do it from.
     */
    if (s_owner != NULL && s_owner != screen) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: %s -> %s",
                   s_owner->name, screen->name);
    } else {
        espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: %s", screen->name);
    }

    /* The pointer is its owner's: a new one shows its own, or none. */
    if (s_owner != screen && s_canvas != NULL) {
        espix_canvas_lock(s_canvas);
        espix_canvas_cursor_at(s_canvas, 0, 0, false);
        espix_canvas_unlock(s_canvas);
    }
    /* Whoever had it goes back when this one gives it up; past the depth the oldest is dropped. */
    if (s_owner != NULL && s_owner != screen) {
        if (s_prev_n < ESPIX_SCREEN_PREV_MAX) {
            s_prev[s_prev_n++] = s_owner;
        } else {
            memmove(&s_prev[0], &s_prev[1],
                    sizeof(s_prev[0]) * (ESPIX_SCREEN_PREV_MAX - 1));
            s_prev[ESPIX_SCREEN_PREV_MAX - 1] = s_owner;
        }
    }
    s_owner = screen;
    display_owner_mode(screen);
    if (screen->repaint != NULL) {
        screen->repaint(screen->ctx);
    }
    return ESP_OK;
}

/*
 * While an app is starting, the console is deliberately NOT brought back. The
 * app has just freed the desktop to make room for itself, and re-creating the
 * console's canvas in that window would spend the memory the app is waiting
 * for -- as well as putting a console on screen for the second it takes to
 * load. The canvas is cleared instead, so the viewer sees a blank screen until
 * the app draws its first frame.
 */
static bool s_hold_default;

void espix_display_hold(bool on)
{
    s_hold_default = on;
}

/* screen taken out of the restore stack: one that gives up the screen while displaced is never put back. */
static void prev_drop(const espix_screen_t *screen)
{
    int n = 0;
    for (int i = 0; i < s_prev_n; i++) {
        if (s_prev[i] != screen) {
            s_prev[n++] = s_prev[i];
        }
    }
    for (int i = n; i < s_prev_n; i++) {
        s_prev[i] = NULL;
    }
    s_prev_n = n;
}

void espix_display_release(const espix_screen_t *screen)
{
    if (s_owner != screen) {
        prev_drop(screen);
        return;
    }

    s_owner = NULL;
    if (s_canvas != NULL) {
        espix_canvas_lock(s_canvas);
        espix_canvas_cursor_at(s_canvas, 0, 0, false);
        espix_canvas_unlock(s_canvas);
    }

    /*
     * And the canvas goes back to the size the app borrowed it at -- before
     * anything else draws, whoever that turns out to be. An app that closes
     * still holds its memory, so this can fail; espix_display_settle() retries
     * once the app has gone.
     */
    mode_restore();

    /* The screen that had it before comes back: the desktop an app was run from, or the console. */
    prev_drop(screen);
    if (s_prev_n > 0) {
        const espix_screen_t *const prev = s_prev[--s_prev_n];

        s_prev[s_prev_n] = NULL;
        s_owner = prev;
        display_owner_mode(prev);
        if (prev->repaint != NULL) {
            prev->repaint(prev->ctx);
        }
        return;
    }

    if (s_hold_default && s_canvas != NULL) {
        /*
         * The canvas's own size, not the build-time default: an app that took
         * it at 320x240 gives it back at the desktop's size, and clearing the
         * built-in one would leave the game's pixels down the right-hand side.
         */
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, 0x0000);
        espix_canvas_unlock(s_canvas);
        return;
    }

    /*
     * Whatever a viewer should see when nothing owns the screen. The console
     * re-claims itself if it is still running -- which is what makes
     * "desktop stop" bring it back -- and the built-in content is the floor
     * when there is no console either.
     */
    if (s_default.start != NULL && (s_default_up || s_viewer)) {
        if (s_default.start() == ESP_OK) {
            s_default_up = true;
            return;
        }
    }

    /*
     * Nothing to fall back to, so the floor is a plain background rather than
     * content. The desktop is a client now, like the console, so the service
     * has nothing of its own to draw.
     */
    espix_klog(ESPIX_KLOG_INFO, TAG, "screen owner: none");
    if (s_canvas != NULL) {
        /* The canvas's own size: the floor has to cover whatever it is now. */
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, COL_BG);
        espix_canvas_unlock(s_canvas);
    }
}

void espix_display_settle(void)
{
    if (!s_mode_restore_valid || (s_owner != NULL && s_owner->full_w > 0)) {
        return;
    }
    mode_restore();
    if (!s_mode_restore_valid && s_owner == NULL && s_canvas != NULL) {
        const espix_rect_t all = { 0, 0, espix_canvas_width(s_canvas),
                                   espix_canvas_height(s_canvas) };

        espix_canvas_lock(s_canvas);
        espix_canvas_fill(s_canvas, all, COL_BG);
        espix_canvas_unlock(s_canvas);
    }
}

const char *espix_display_owner(void)
{
    return s_owner != NULL ? s_owner->name : "";
}

bool espix_display_lossless(void)
{
    return s_owner != NULL && s_owner->lossless;
}

bool espix_display_owns(const espix_screen_t *screen)
{
    return screen != NULL && s_owner == screen;
}

void espix_display_set_default(const espix_display_default_t *def)
{
    if (def != NULL) {
        s_default = *def;
    } else {
        memset(&s_default, 0, sizeof(s_default));
    }
}

void espix_display_viewer_attached(void)
{
    /*
     * Only when nothing else owns the screen. A desktop that is already
     * running is what the viewer should see -- starting a console over it
     * would be the server second-guessing the user.
     */
    s_viewer = true;

    if (s_owner == NULL && s_default.start != NULL) {
        if (s_default.start() == ESP_OK) {
            s_default_up = true;
        }
    }
}

bool espix_display_frame_taken(uint32_t seq)
{
    const espix_canvas_t *c = espix_display_canvas();

    return !s_viewer || c == NULL || espix_canvas_taken(c, seq);
}

void espix_display_viewer_detached(void)
{
    s_viewer = false;
    espix_display_taken();      /* with nobody to send to, whatever waited is taken */

    if (s_default_up && s_default.stop != NULL) {
        s_default.stop();
        s_default_up = false;
    }
}

/* ------------------------------------------------------------------ */
/* Service                                                             */
/* ------------------------------------------------------------------ */

espix_canvas_t *espix_display_canvas(void) { return s_canvas; }
bool            espix_display_ready(void)  { return s_up; }

/*
 * The one place the canvas changes size. Persisting is the whole difference
 * between the user choosing a desktop resolution, which is remembered, and an
 * app's own mode being applied and put back, which is not -- /etc/display.conf
 * is the user's to write and not an app's.
 */
static esp_err_t display_set_size(int w, int h, bool persist)
{
    if (!s_up || s_canvas == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (w == espix_canvas_width(s_canvas) && h == espix_canvas_height(s_canvas)) {
        return ESP_OK;
    }

    const esp_err_t err = espix_canvas_resize(s_canvas, w, h);
    if (err != ESP_OK) {
        return err;
    }

    /* The pointer is the service's, not an owner's; keep it on the new screen. */
    if (s_ptr_x > w - 1) { s_ptr_x = w - 1; }
    if (s_ptr_y > h - 1) { s_ptr_y = h - 1; }

    if (persist) {
        /* Remembered, so a reboot comes back at the size that was chosen. */
        display_conf_write(w, h);
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "display resized to %dx%d", w, h);

    /*
     * The owner re-lays out from its own model. Called with the canvas
     * unlocked: the callback draws, and it must take the lock itself like any
     * other draw.
     */
    if (s_owner != NULL && s_owner->resized != NULL) {
        s_owner->resized(s_owner->ctx);
    }
    return ESP_OK;
}

esp_err_t espix_display_resize(int w, int h)
{
    return display_set_size(w, h, true);
}

static esp_err_t display_up(void)
{
    if (s_up) {
        return ESP_OK;
    }

    /* Whatever /etc/display.conf last saved, or the built-in default. */
    int w = ESPIX_DISPLAY_W, h = ESPIX_DISPLAY_H;
    (void)display_conf_read(&w, &h);

    s_canvas = espix_canvas_new(w, h, "espix");
    if (s_canvas == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot allocate a %dx%d canvas", w, h);
        return ESP_ERR_NO_MEM;
    }

    /*
     * No task and no queue of this service's own. Input is dispatched in the
     * poster's context and the owner draws, so a task would buy nothing but a
     * copy per event and a priority puzzle -- which is exactly what the old
     * desktop task needed one to paper over.
     */
    s_ptr_x = w / 3;
    s_ptr_y = h / 3;

    s_up = true;

    /*
     * The whole screen is damage once, so a client that asks for an
     * incremental update before it has ever seen a frame still gets one. Well
     * behaved clients ask for a full update first and this is simply dropped.
     */
    espix_canvas_lock(s_canvas);
    espix_canvas_damage(s_canvas, (espix_rect_t){ 0, 0, w, h });
    espix_canvas_unlock(s_canvas);

    /*
     * Cleared rather than painted: what goes on the screen is an owner's
     * business and there is none yet. A viewer that attaches gets the console;
     * one that attaches while something already owns the screen gets that.
     */
    espix_canvas_lock(s_canvas);
    espix_canvas_fill(s_canvas, (espix_rect_t){ 0, 0, w, h }, COL_BG);
    espix_canvas_unlock(s_canvas);

    espix_klog(ESPIX_KLOG_INFO, TAG, "display %dx%d up", w, h);
    return ESP_OK;
}

static void display_down(void)
{
    if (!s_up) {
        return;
    }

    /*
     * An owner that outlived its canvas would be holding a pointer to freed
     * memory, and its own teardown is what releases it -- so say so rather than
     * guessing at a teardown from here.
     */
    if (s_owner != NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "display stopped while %s still owned the screen",
                   s_owner->name);
        s_owner = NULL;
    }
    s_prev_n = 0;

    if (s_canvas != NULL) {
        espix_canvas_free(s_canvas);
        s_canvas = NULL;
    }

    s_up = false;
}

esp_err_t espix_display_start(void) { return display_up(); }
void      espix_display_stop(void)  { display_down(); }

/* Defined in rfb.c: the RFB listener is a backend of this service. */
esp_err_t espix_display_rfb_listen(uint16_t port);
void      espix_display_rfb_stop(void);

/* The viewer only: the desktop on the canvas may be what asked for the shutdown. */
static void vnc_shutdown(int64_t deadline_us)
{
    (void)deadline_us;
    espix_display_vnc_stop();
}

esp_err_t espix_display_vnc_start(uint16_t port)
{
    if (port == 0) {
        port = 5900;
    }

    /* Already serving: a second start is only an error if it disagrees about
     * the port, and in neither case may it disturb the desktop underneath. */
    if (espix_display_vnc_running()) {
        return espix_display_vnc_port() == port ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    /*
     * The backend needs a canvas; the canvas does not need the backend. Brought
     * up here for convenience -- "vnc start" on a cold board should just work
     * -- but only taken back down on the failure path if this call is what
     * brought it up.
     */
    const bool      was_up = s_up;
    const esp_err_t err    = display_up();
    if (err != ESP_OK) {
        return err;
    }

    const esp_err_t lerr = espix_display_rfb_listen(port);
    if (lerr != ESP_OK) {
        if (!was_up) {
            display_down();
        }
        return lerr;
    }
    (void)espix_shutdown_add(ESPIX_SHUTDOWN_HARDWARE, vnc_shutdown, "display");
    return ESP_OK;
}

void espix_display_vnc_stop(void)
{
    /*
     * The backend only: the canvas outlives it, which is the whole point of the
     * split. "display stop" is what frees the memory, and the command says so
     * rather than leaving someone to wonder where two megabytes went.
     */
    espix_display_rfb_stop();
}
