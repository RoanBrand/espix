/*
 * Graphics and input, published to apps.
 *
 * The implementation is thin on purpose: it is the display service's owner
 * model with a poll-shaped face on it. A game wants a framebuffer and the keys,
 * not callbacks, so the owner's input callback writes into a pipe, which the app
 * drains once a frame or sleeps on in poll() beside its sockets and timers.
 *
 * One static handle, not one per app, and that is deliberate. The display keeps
 * a pointer to the screen it was handed, and an app's heap does not outlive it:
 * a program killed mid-frame would leave the service holding a pointer into
 * freed memory. The handle lives in the firmware instead, and the process's end
 * releases it (espix_gfx_gone()) if the app did not.
 */

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <termios.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "esp_elf.h"

#include "espix_display.h"
#include "espix_gfx.h"
#include "espix_gfx_wm.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_proc_priv.h"
#include "espix_syscall.h"
#include "espix_tty.h"
#include "umode_sys.h"

#define TAG "gfx"

struct espix_gfx {
    espix_screen_t screen;      /* what the display calls; see the note above */
    espix_pipe_t  *events;      /* struct espix_input after struct espix_input */
    int            events_fd;   /* the app's descriptor on them, or -1 */
    bool           open;
    bool           canvas_locked;
    espix_pid_t    lock_pid;    /* who holds the canvas; see espix_gfx_recover() */
    espix_pid_t    owner;       /* the process that opened the screen */
    espix_tty_t   *tty;         /* the terminal it was started from, held; NULL for none */
    bool           ctrl;        /* a Control key is down */
    espix_gfx_win_t *win;       /* this handle's window; NULL for the screen */
    /* Pacing: what was presented as of canvas seq frame_seq waits to be taken (frame_owed). The last
     * FRAME ends at frame_end: another only once it is read, so they never crowd the keys out. */
    uint32_t       frame_seq;
    uint32_t       frame_end;
    bool           frame_owed;
};

struct espix_gfx_surface {
    espix_surface_t            *s;
    espix_pid_t                 owner;  /* the process that made it, which frees it if it dies holding it */
    struct espix_gfx_surface   *next;
};

/* An app's surfaces, so its end frees what it did not (espix_gfx_gone()). */
static portMUX_TYPE          s_surf_mux = portMUX_INITIALIZER_UNLOCKED;
static espix_gfx_surface_t  *s_surfs;

static struct espix_gfx s_gfx;

/*
 * The canvas lock, with a note of who holds it.
 *
 * A task deleted between the take and the give leaves the mutex held by a TCB
 * that no longer exists, and every later lock -- the desktop repainting, the
 * VNC task encoding -- waits forever, which on this board is a watchdog reset
 * rather than a stuck picture. The gfx handle is firmware memory and outlives
 * the app, so it can remember the holder and orphan the lock once the process
 * is gone; see espix_gfx_recover(). Keyed on the pid, never the task handle,
 * because a deleted task's TCB is freed; a thread's is its process's.
 *
 * That is a fault's end. A kill waits for the lock to be given back.
 */
static void gfx_canvas_take(espix_canvas_t *c)
{
    espix_proc_nokill_enter();
    espix_canvas_lock(c);
    s_gfx.lock_pid      = espix_proc_self_pid();
    s_gfx.canvas_locked = true;
}

static void gfx_canvas_give(espix_canvas_t *c)
{
    s_gfx.canvas_locked = false;
    espix_canvas_unlock(c);
    espix_proc_nokill_leave();
}

void espix_gfx_recover(espix_pid_t pid)
{
    if (s_gfx.canvas_locked && s_gfx.lock_pid == pid) {
        espix_canvas_t *c = espix_display_canvas();
        if (c != NULL) {
            espix_canvas_orphan(c);     /* not give: the holder TCB is gone */
        }
        s_gfx.canvas_locked = false;
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "canvas orphaned: pid %d died holding it", (int)pid);
    }
}

static void win_close(espix_gfx_win_t *c);
static espix_gfx_win_t *win_of(espix_pid_t pid);

void espix_gfx_gone(espix_pid_t pid)
{
    /* Killed, crashed or hung up without closing: the screen and windows go as a close would. */
    if (s_gfx.owner == pid) {
        s_gfx.events_fd = -1;       /* its descriptors have gone already */
        espix_gfx_close(&s_gfx);
    }
    for (espix_gfx_win_t *c; (c = win_of(pid)) != NULL;) {
        win_close(c);
    }
    /* And the surfaces it held, after the windows that may show them. */
    for (;;) {
        espix_gfx_surface_t *g = NULL;
        taskENTER_CRITICAL(&s_surf_mux);
        for (espix_gfx_surface_t **pp = &s_surfs; *pp != NULL; pp = &(*pp)->next) {
            if ((*pp)->owner == pid) {
                g   = *pp;
                *pp = g->next;
                break;
            }
        }
        taskEXIT_CRITICAL(&s_surf_mux);
        if (g == NULL) {
            break;
        }
        espix_surface_free(g->s);
        free(g);
    }
}

/*
 * A Control key the app's terminal would signal on -- ^C, ^\ and ^Z by default -- goes to that
 * terminal, which signals its foreground group as for one typed there. Only with ISIG on: an
 * app that turned it off, or one started without a terminal (a desktop icon), gets the key.
 */
static bool to_terminal(struct espix_gfx *g, uint32_t keysym)
{
    if (g->tty == NULL || !g->ctrl) {
        return false;
    }
    const uint32_t k = (keysym >= 'A' && keysym <= 'Z') ? keysym + 32 : keysym;
    if (!((k >= 'a' && k <= 'z') || k == '\\')) {
        return false;
    }
    const cc_t c = (cc_t)(k & 0x1F);
    struct termios tio;

    espix_tty_getattr(g->tty, &tio);
    if (!(tio.c_lflag & ISIG) || (c != tio.c_cc[VINTR] && c != tio.c_cc[VQUIT] && c != tio.c_cc[VSUSP])) {
        return false;
    }
    (void)espix_tty_input(g->tty, &c, 1);
    return true;
}

/* Dropped when the app has left 4 KB of them unread. */
static bool event_put(struct espix_gfx *g, const espix_input_event_t *ev, uint32_t *end)
{
    const struct espix_input u = {
        .kind = ev->kind, .x = ev->x, .y = ev->y, .buttons = ev->buttons, .keysym = ev->keysym, .down = ev->down,
    };
    return espix_kpipe_put(&g->events, &u, sizeof(u), end);
}

/* Runs in whoever posted the input -- the RFB connection task. Never blocks: an
 * app that does not read loses the event rather than stalling the viewer. */
static void gfx_input(void *ctx, const espix_input_event_t *ev)
{
    struct espix_gfx *g = ctx;

    if (ev->kind == ESPIX_INPUT_KEY) {
        if (ev->keysym == 0xFFE3 || ev->keysym == 0xFFE4) {     /* Control_L, Control_R */
            g->ctrl = ev->down;
        } else if (ev->down && to_terminal(g, ev->keysym)) {
            return;
        }
    }
    (void)event_put(g, ev, NULL);
}

/*
 * The app redraws on its own loop, so a repaint request has nothing to do; a
 * resize is the same, because the app asks for the new size on its next frame.
 * Both are required by the owner interface, so they exist and do nothing rather
 * than not existing.
 */
static void gfx_repaint(void *ctx) { (void)ctx; }
static void gfx_resized(void *ctx) { (void)ctx; }

/*
 * Claim the screen, and take the canvas at full_w x full_h while this app owns
 * it. A separate entry point rather than two arguments on espix_gfx_open(),
 * and that is deliberate: the two are resolved by name at load, so an app built
 * against the old one would otherwise hand two registers of whatever happened
 * to be in them to the display as its video mode.
 */
espix_gfx_t *espix_gfx_open_mode(int full_w, int full_h)
{
    if (espix_display_canvas() == NULL) {
        return NULL;            /* no display up: nothing to draw on */
    }

    s_gfx.screen = (espix_screen_t){
        .name    = "app",
        .input   = gfx_input,
        .repaint = gfx_repaint,
        .resized = gfx_resized,
        /* What the app asked for, applied while it owns the canvas. */
        .full_w  = full_w,
        .full_h  = full_h,
        .ctx     = &s_gfx,
    };

    if (espix_display_claim(&s_gfx.screen) != ESP_OK) {
        return NULL;
    }
    espix_kpipe_close(&s_gfx.events);       /* an app's that opened twice */
    if (!espix_kpipe_open(&s_gfx.events)) {
        espix_display_release(&s_gfx.screen);
        return NULL;
    }
    espix_tty_t *const tty = espix_proc_std_tty();

    if (s_gfx.tty != NULL) {
        espix_tty_put(s_gfx.tty);
    }
    s_gfx.tty   = (tty != NULL) ? espix_tty_get(tty) : NULL;
    s_gfx.owner        = espix_proc_self_pid();
    s_gfx.ctrl         = false;
    s_gfx.frame_owed   = false;
    s_gfx.frame_end    = 0;
    s_gfx.events_fd    = -1;
    s_gfx.open         = true;
    return &s_gfx;
}

/* The whole of the original: claim the screen, ask for no size in particular. */
espix_gfx_t *espix_gfx_open(void)
{
    return espix_gfx_open_mode(0, 0);
}

/* ------------------------------------------------------------------ */
/* Windows (espix_gfx_wm.h)                                            */
/* ------------------------------------------------------------------ */

/*
 * The app and the WM never wait on each other's work. `drawing` and `reading` are flags
 * under a spinlock, not a lock held across either side's drawing: a lock a killed app held
 * would be one its process could never give back. The WM skips what the app is drawing
 * (`deferred`) and redraws it at the app's next commit; the app waits out at most one of
 * the WM's copies.
 */
struct espix_gfx_win {
    struct espix_gfx  g;            /* the app's handle */
    espix_surface_t  *buf;          /* the content */
    espix_surface_t  *next_buf;     /* a resize's, taken in when the app stops drawing */
    void             *wm;           /* the WM's handle; NULL once it let go */
    espix_rect_t      commit;       /* changed, and not yet taken by the WM */
    espix_rect_t      deferred;     /* what the WM found the app drawing */
    bool              drawing, reading;
    bool              attached;     /* buf is the app's surface, a reference (espix_gfx_attach) */
    bool              lost;
    bool              close_asked;
    espix_gfx_win_t  *next;
};

static portMUX_TYPE          s_win_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t     s_win_lock;    /* the list and the WM */
static const espix_gfx_wm_t *s_wm;
static espix_gfx_win_t      *s_wins;

/* A FRAME for g once what it presented has been taken. */
static void frame_check(struct espix_gfx *g)
{
    taskENTER_CRITICAL(&s_win_mux);
    const bool taken = g->frame_owed && espix_display_frame_taken(g->frame_seq);
    if (taken) {
        g->frame_owed = false;
    }
    taskEXIT_CRITICAL(&s_win_mux);
    if (taken && espix_kpipe_read_to(&g->events, g->frame_end)) {
        const espix_input_event_t ev = { .kind = ESPIX_INPUT_FRAME };
        (void)event_put(g, &ev, &g->frame_end);
    }
}

static void frame_owe(struct espix_gfx *g, uint32_t seq)
{
    taskENTER_CRITICAL(&s_win_mux);
    g->frame_seq  = seq;
    g->frame_owed = true;
    taskEXIT_CRITICAL(&s_win_mux);
    frame_check(g);
}

static bool rect_empty(espix_rect_t r)
{
    return r.w <= 0 || r.h <= 0;
}

static espix_rect_t rect_join(espix_rect_t a, espix_rect_t b)
{
    if (rect_empty(a)) {
        return b;
    }
    if (rect_empty(b)) {
        return a;
    }
    const int x1 = MIN(a.x, b.x), y1 = MIN(a.y, b.y);
    const int x2 = MAX(a.x + a.w, b.x + b.w), y2 = MAX(a.y + a.h, b.y + b.h);
    return (espix_rect_t){ x1, y1, x2 - x1, y2 - y1 };
}

static espix_rect_t rect_clip(espix_rect_t r, int w, int h)
{
    const int x1 = MAX(r.x, 0), y1 = MAX(r.y, 0);
    const int x2 = MIN(r.x + r.w, w), y2 = MIN(r.y + r.h, h);
    return (espix_rect_t){ x1, y1, MAX(x2 - x1, 0), MAX(y2 - y1, 0) };
}

static void win_lock(void)
{
    xSemaphoreTake(s_win_lock, portMAX_DELAY);
}

static void win_unlock(void)
{
    xSemaphoreGive(s_win_lock);
}

static bool win_listed(const espix_gfx_win_t *c)
{
    for (const espix_gfx_win_t *w = s_wins; w != NULL; w = w->next) {
        if (w == c) {
            return true;
        }
    }
    return false;
}

static espix_gfx_win_t *win_of(espix_pid_t pid)
{
    espix_gfx_win_t *c = NULL;

    if (s_win_lock == NULL) {
        return NULL;
    }
    win_lock();
    for (c = s_wins; c != NULL && c->g.owner != pid; c = c->next) {
    }
    win_unlock();
    return c;
}

static void win_event(espix_gfx_win_t *c, espix_input_kind_t kind)
{
    const espix_input_event_t ev = { .kind = kind };
    (void)event_put(&c->g, &ev, NULL);
}

/* The app takes its buffer, once the WM is not copying from it. */
static void win_begin(espix_gfx_win_t *c)
{
    for (;;) {
        taskENTER_CRITICAL(&s_win_mux);
        if (!c->reading) {
            c->drawing = true;
            taskEXIT_CRITICAL(&s_win_mux);
            return;
        }
        taskEXIT_CRITICAL(&s_win_mux);
        vTaskDelay(1);
    }
}

/* The old content in the new buffer's corner. */
static void win_copy(espix_surface_t *to, espix_surface_t *from)
{
    const int fw = espix_surface_width(from);

    espix_surface_blit(to, 0, 0, espix_surface_pixels(from), MIN(fw, espix_surface_width(to)),
                       MIN(espix_surface_height(from), espix_surface_height(to)), fw);
}

/* The app is done drawing, having changed r (content coordinates; empty for nothing). */
static void win_end(espix_gfx_win_t *c, espix_rect_t r)
{
    taskENTER_CRITICAL(&s_win_mux);
    espix_surface_t *const nb = c->next_buf;
    c->next_buf = NULL;
    taskEXIT_CRITICAL(&s_win_mux);

    /* Resized while the app drew: still `drawing`, so the WM reads neither buffer. */
    espix_surface_t *old = NULL;
    if (nb != NULL) {
        win_copy(nb, c->buf);
        r = (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX };
    }
    const espix_surface_t *const b = (nb != NULL) ? nb : c->buf;
    r = rect_clip(r, espix_surface_width(b), espix_surface_height(b));
    taskENTER_CRITICAL(&s_win_mux);
    if (nb != NULL) {
        old    = c->buf;
        c->buf = nb;
    }
    c->drawing  = false;
    r           = rect_join(r, c->deferred);
    c->deferred = (espix_rect_t){ 0, 0, 0, 0 };
    c->commit   = rect_join(c->commit, r);
    taskEXIT_CRITICAL(&s_win_mux);
    espix_surface_free(old);

    const espix_gfx_wm_t *wm = s_wm;
    if (!rect_empty(r) && wm != NULL) {
        wm->wake();
    }
}

/* The app's own surface is the window's content from now on, having changed r; the old buffer goes. */
static void win_attach(espix_gfx_win_t *c, espix_surface_t *s, espix_rect_t r)
{
    espix_surface_t *old, *stale;

    (void)espix_surface_ref(s);
    for (;;) {
        taskENTER_CRITICAL(&s_win_mux);
        if (!c->reading && !c->drawing) {
            break;
        }
        taskEXIT_CRITICAL(&s_win_mux);
        vTaskDelay(1);
    }
    if (c->buf != s) {
        old    = c->buf;
        c->buf = s;
        r      = (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX };
    } else {
        old = s;                /* already shown: the reference just taken goes back */
    }
    stale       = c->next_buf;
    c->next_buf = NULL;
    c->attached = true;
    r           = rect_clip(r, espix_surface_width(s), espix_surface_height(s));
    c->commit   = rect_join(c->commit, r);
    taskEXIT_CRITICAL(&s_win_mux);
    espix_surface_free(old);
    espix_surface_free(stale);

    const espix_gfx_wm_t *wm = s_wm;
    if (!rect_empty(r) && wm != NULL) {
        wm->wake();
    }
}

static espix_gfx_win_t *win_open(const char *title, int w, int h, unsigned flags)
{
    win_lock();
    const espix_gfx_wm_t *wm = s_wm;
    win_unlock();
    if (wm == NULL) {
        return NULL;
    }
    espix_gfx_win_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_DEFAULT);
    if (c == NULL) {
        return NULL;
    }
    if (!espix_kpipe_open(&c->g.events)) {
        free(c);
        return NULL;
    }
    c->g.events_fd = -1;
    const espix_proc_slot_t *self = espix_proc_self();
    if (title == NULL) {
        title = (self != NULL) ? self->info.name : "app";
    }
    espix_tty_t *const tty = espix_proc_std_tty();
    c->g.win   = c;
    c->g.owner = espix_proc_self_pid();
    c->g.tty   = (tty != NULL) ? espix_tty_get(tty) : NULL;
    c->g.open  = true;

    /* Listed first: the WM may call back before open returns. */
    win_lock();
    c->next = s_wins;
    s_wins  = c;
    win_unlock();

    void *h_wm = wm->open(c, title, &w, &h, flags);
    espix_surface_t *buf = (h_wm != NULL) ? espix_surface_new(w, h) : NULL;
    if (buf != NULL) {
        espix_surface_fill(buf, (espix_rect_t){ 0, 0, w, h }, 0);
    }
    win_lock();
    if (!c->lost) {
        c->wm = h_wm;
    }
    win_unlock();
    taskENTER_CRITICAL(&s_win_mux);
    c->buf = buf;
    taskEXIT_CRITICAL(&s_win_mux);
    if (buf == NULL) {
        win_close(c);
        return NULL;
    }
    espix_klog(ESPIX_KLOG_INFO, TAG, "pid %d: a %dx%d window", (int)c->g.owner, w, h);
    return c;
}

static void win_close(espix_gfx_win_t *c)
{
    win_lock();
    espix_gfx_win_t **pp = &s_wins;
    while (*pp != NULL && *pp != c) {
        pp = &(*pp)->next;
    }
    if (*pp != NULL) {
        *pp = c->next;
    }
    void *const                 h  = c->wm;
    const espix_gfx_wm_t *const wm = s_wm;
    c->wm = NULL;
    win_unlock();

    /* The WM reads the buffer until its close returns. */
    if (h != NULL && wm != NULL) {
        wm->close(h);
    }
    espix_surface_free(c->buf);
    espix_surface_free(c->next_buf);
    espix_kpipe_close(&c->g.events);
    if (c->g.tty != NULL) {
        espix_tty_put(c->g.tty);
    }
    free(c);
}

espix_gfx_t *espix_gfx_open_window(const char *title, int w, int h, unsigned flags)
{
    if (w < 0 || h < 0 || w > 4096 || h > 4096) {
        return NULL;
    }
    if (!(flags & ESPIX_GFX_FULLSCREEN) && espix_display_canvas() != NULL) {
        espix_gfx_win_t *c = win_open(title, w, h, flags);
        if (c != NULL) {
            return &c->g;
        }
    }
    return espix_gfx_open_mode(w, h);
}

void espix_gfx_size_hints(espix_gfx_t *g, int min_w, int min_h, int max_w, int max_h)
{
    if (g == NULL || g->win == NULL) {
        return;
    }
    win_lock();
    void *const                 h  = g->win->wm;
    const espix_gfx_wm_t *const wm = s_wm;
    win_unlock();
    if (h != NULL && wm != NULL && wm->hints != NULL) {
        wm->hints(h, min_w, min_h, max_w, max_h);
    }
}

bool espix_gfx_is_window(const espix_gfx_t *g)
{
    return g != NULL && g->win != NULL;
}

void espix_gfx_wm_set(const espix_gfx_wm_t *wm)
{
    win_lock();
    s_wm = wm;
    win_unlock();
}

bool espix_gfx_win_damage(espix_gfx_win_t *c, espix_rect_t *r)
{
    taskENTER_CRITICAL(&s_win_mux);
    *r        = c->commit;
    c->commit = (espix_rect_t){ 0, 0, 0, 0 };
    taskEXIT_CRITICAL(&s_win_mux);
    return !rect_empty(*r);
}

bool espix_gfx_win_draw(espix_gfx_win_t *c, espix_canvas_t *cv, int x, int y, espix_rect_t clip,
                        espix_px_t fill)
{
    const espix_rect_t r = { clip.x - x, clip.y - y, clip.w, clip.h };

    taskENTER_CRITICAL(&s_win_mux);
    if (c->drawing || c->buf == NULL) {
        c->deferred = rect_join(c->deferred, r);
        taskEXIT_CRITICAL(&s_win_mux);
        espix_canvas_fill(cv, clip, fill);
        return false;
    }
    c->reading = true;
    taskEXIT_CRITICAL(&s_win_mux);

    const int bw = espix_surface_width(c->buf), bh = espix_surface_height(c->buf);
    const espix_rect_t in = rect_clip(r, bw, bh);
    if (!rect_empty(in)) {
        espix_canvas_blit_surface_rect(cv, x, y, c->buf, in);
    }
    /* Past the buffer's right and bottom: a window resized before its app has drawn at the size. */
    const int rx = MAX(r.x, bw), by = MAX(r.y, bh);
    if (r.x + r.w > rx) {
        espix_canvas_fill(cv, (espix_rect_t){ x + rx, clip.y, r.x + r.w - rx, clip.h }, fill);
    }
    if (r.y + r.h > by && MIN(r.x + r.w, bw) > r.x) {
        espix_canvas_fill(cv, (espix_rect_t){ clip.x, y + by, MIN(r.x + r.w, bw) - r.x, r.y + r.h - by }, fill);
    }

    taskENTER_CRITICAL(&s_win_mux);
    c->reading = false;
    taskEXIT_CRITICAL(&s_win_mux);
    return true;
}

void espix_gfx_win_composited(espix_gfx_win_t *c, uint32_t seq)
{
    frame_owe(&c->g, seq);
}

/* The display took the canvas's changes: whoever waited on them gets a FRAME. Its task's. */
static void gfx_taken(void)
{
    frame_check(&s_gfx);
    if (s_win_lock == NULL) {
        return;
    }
    win_lock();
    for (espix_gfx_win_t *c = s_wins; c != NULL; c = c->next) {
        frame_check(&c->g);
    }
    win_unlock();
}

bool espix_gfx_win_resize(espix_gfx_win_t *c, int w, int h)
{
    taskENTER_CRITICAL(&s_win_mux);
    const espix_surface_t *cur  = (c->next_buf != NULL) ? c->next_buf : c->buf;
    const bool             same = cur == NULL || (espix_surface_width(cur) == w && espix_surface_height(cur) == h);
    taskEXIT_CRITICAL(&s_win_mux);
    if (w <= 0 || h <= 0) {
        return false;
    }
    if (same) {
        return true;
    }
    if (c->attached) {
        /* The app draws its own surfaces: it is told, and attaches one at the new size. */
        const espix_input_event_t ev = { .kind = ESPIX_INPUT_RESIZE, .x = (int16_t)w, .y = (int16_t)h };
        (void)event_put(&c->g, &ev, NULL);
        return true;
    }
    espix_surface_t *nb = espix_surface_new(w, h);
    if (nb == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: no room for a %dx%d window", (int)c->g.owner, w, h);
        return false;
    }
    espix_surface_fill(nb, (espix_rect_t){ 0, 0, w, h }, 0);

    espix_surface_t *stale = NULL, *old = NULL;
    taskENTER_CRITICAL(&s_win_mux);
    const bool now = !c->drawing;
    if (now) {
        c->reading = true;      /* the app waits while the old pixels move */
    } else {
        stale       = c->next_buf;
        c->next_buf = nb;
    }
    taskEXIT_CRITICAL(&s_win_mux);
    if (now) {
        win_copy(nb, c->buf);
        taskENTER_CRITICAL(&s_win_mux);
        old         = c->buf;
        stale       = c->next_buf;
        c->buf      = nb;
        c->next_buf = NULL;
        c->reading  = false;
        taskEXIT_CRITICAL(&s_win_mux);
    }
    espix_surface_free(old);
    espix_surface_free(stale);

    const espix_input_event_t ev = { .kind = ESPIX_INPUT_RESIZE, .x = (int16_t)w, .y = (int16_t)h };
    (void)event_put(&c->g, &ev, NULL);
    return true;
}

static void gfx_input(void *ctx, const espix_input_event_t *ev);

void espix_gfx_win_input(espix_gfx_win_t *c, const espix_input_event_t *ev)
{
    gfx_input(&c->g, ev);
}

void espix_gfx_win_close_request(espix_gfx_win_t *c)
{
    if (!c->close_asked) {
        c->close_asked = true;
        win_event(c, ESPIX_INPUT_CLOSE);
        return;
    }
    espix_klog(ESPIX_KLOG_INFO, TAG, "pid %d: closed again, so ended", (int)c->g.owner);
    (void)espix_proc_signal(c->g.owner, SIGTERM);
}

void espix_gfx_win_lost(espix_gfx_win_t *c)
{
    win_lock();
    if (win_listed(c)) {
        c->lost = true;
        c->wm   = NULL;
        win_event(c, ESPIX_INPUT_CLOSE);
    }
    win_unlock();
}

void espix_gfx_close(espix_gfx_t *g)
{
    if (g == NULL || !g->open) {
        return;
    }
    if (g->events_fd >= 0 && g->owner == espix_proc_self_pid()) {
        um_fd_close(espix_posix_thread_of(espix_proc_self())->proc, (uint32_t)g->events_fd);
    }
    if (g->win != NULL) {
        win_close(g->win);
        return;
    }
    espix_display_release(&g->screen);
    espix_kpipe_close(&g->events);
    g->open = false;
    if (g->tty != NULL) {
        espix_tty_put(g->tty);
        g->tty = NULL;
    }
}

espix_gfx_fb_t espix_gfx_lock(espix_gfx_t *g)
{
    espix_gfx_fb_t fb = { 0, 0, 0, NULL };
    espix_canvas_t *c;

    if (g == NULL || !g->open) {
        return fb;
    }
    if (g->win != NULL) {
        win_begin(g->win);
        fb.w      = espix_surface_width(g->win->buf);
        fb.h      = espix_surface_height(g->win->buf);
        fb.stride = fb.w;
        fb.pixels = espix_surface_pixels(g->win->buf);
        return fb;
    }
    c = espix_display_canvas();
    if (c == NULL) {
        return fb;
    }

    gfx_canvas_take(c);
    fb.w      = espix_canvas_width(c);
    fb.h      = espix_canvas_height(c);
    fb.stride = fb.w;
    fb.pixels = espix_canvas_pixels(c);
    return fb;
}

void espix_gfx_present_rect(espix_gfx_t *g, int x, int y, int w, int h)
{
    espix_canvas_t *c;

    if (g == NULL || !g->open) {
        return;
    }
    if (g->win != NULL) {
        win_end(g->win, (espix_rect_t){ x, y, w, h });
        return;
    }
    c = espix_display_canvas();
    if (c == NULL) {
        return;
    }
    espix_canvas_damage(c, (espix_rect_t){ x, y, w, h });
    const uint32_t seq = espix_canvas_seq(c);
    gfx_canvas_give(c);
    frame_owe(g, seq);
}

void espix_gfx_present(espix_gfx_t *g)
{
    espix_canvas_t *c;

    if (g == NULL || !g->open) {
        return;
    }
    if (g->win != NULL) {
        win_end(g->win, (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX });
        return;
    }
    c = espix_display_canvas();
    if (c == NULL) {
        return;
    }
    espix_canvas_damage(c, (espix_rect_t){ 0, 0, espix_canvas_width(c),
                                           espix_canvas_height(c) });
    const uint32_t seq = espix_canvas_seq(c);
    gfx_canvas_give(c);
    frame_owe(g, seq);
}

void espix_gfx_unlock(espix_gfx_t *g)
{
    espix_canvas_t *c;

    if (g == NULL || !g->open) {
        return;
    }
    if (g->win != NULL) {
        win_end(g->win, (espix_rect_t){ 0, 0, 0, 0 });
        return;
    }
    c = espix_display_canvas();
    if (c != NULL) {
        gfx_canvas_give(c);
    }
}

espix_gfx_surface_t *espix_gfx_surface_new_fmt(int w, int h, espix_fmt_t fmt)
{
    espix_gfx_surface_t *g;
    espix_surface_t     *s = espix_surface_new_fmt(w, h, fmt);

    if (s == NULL) {
        return NULL;
    }
    g = calloc(1, sizeof(*g));
    if (g == NULL) {
        espix_surface_free(s);
        return NULL;
    }
    g->s = s;
    if (espix_proc_self() != NULL) {
        g->owner = espix_proc_self_pid();
        taskENTER_CRITICAL(&s_surf_mux);
        g->next = s_surfs;
        s_surfs = g;
        taskEXIT_CRITICAL(&s_surf_mux);
    }
    return g;
}

espix_gfx_surface_t *espix_gfx_surface_new(int w, int h)
{
    return espix_gfx_surface_new_fmt(w, h, ESPIX_FMT_RGB565);
}

espix_fmt_t espix_gfx_surface_format(const espix_gfx_surface_t *g)
{
    return (g != NULL && g->s != NULL) ? espix_surface_format(g->s) : ESPIX_FMT_RGB565;
}

espix_pic_t espix_gfx_surface_pic(const espix_gfx_surface_t *g)
{
    const int w = espix_surface_width(g->s);

    return (espix_pic_t){
        .px = espix_surface_pixels(g->s), .w = w, .h = espix_surface_height(g->s), .stride = w,
        .fmt = espix_surface_format(g->s), .surface = g,
    };
}

void espix_gfx_surface_free(espix_gfx_surface_t *g)
{
    if (g == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_surf_mux);
    for (espix_gfx_surface_t **pp = &s_surfs; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == g) {
            *pp = g->next;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_surf_mux);
    espix_surface_free(g->s);
    free(g);
}

espix_gfx_fb_t espix_gfx_surface_lock(espix_gfx_surface_t *g)
{
    espix_gfx_fb_t fb = { 0, 0, 0, NULL };

    if (g == NULL || g->s == NULL) {
        return fb;
    }
    espix_surface_lock(g->s);
    fb.w      = espix_surface_width(g->s);
    fb.h      = espix_surface_height(g->s);
    fb.stride = fb.w;
    fb.pixels = espix_surface_pixels(g->s);
    return fb;
}

void espix_gfx_surface_unlock(espix_gfx_surface_t *g)
{
    if (g != NULL && g->s != NULL) {
        espix_surface_unlock(g->s);
    }
}

void espix_gfx_present_surface(espix_gfx_t *g, const espix_gfx_surface_t *s)
{
    espix_canvas_t *c;

    if (g == NULL || !g->open || s == NULL || s->s == NULL) {
        return;
    }
    if (g->win != NULL) {
        win_begin(g->win);
        (void)espix_surface_scale(g->win->buf, s->s);
        win_end(g->win, (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX });
        return;
    }
    c = espix_display_canvas();
    if (c == NULL) {
        return;
    }

    gfx_canvas_take(c);
    espix_canvas_scale_surface(c, s->s);
    const uint32_t seq = espix_canvas_seq(c);
    gfx_canvas_give(c);
    frame_owe(g, seq);
}

bool espix_gfx_present_rect_of(espix_gfx_t *g, const espix_surface_t *s, int x, int y, int w, int h)
{
    espix_canvas_t *c;

    if (g == NULL || !g->open || s == NULL) {
        return false;
    }
    if (espix_surface_format(s) != ESPIX_FMT_RGB565) {
        w = 0;          /* only the whole-surface scale converts a format; a rectangle is copied as 565 */
    }
    if (g->win != NULL) {
        espix_gfx_win_t *const cw = g->win;
        const int sw = espix_surface_width(s);
        espix_rect_t r = (w == 0) ? (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX }
                                  : rect_clip((espix_rect_t){ x, y, w, h }, MIN(sw, espix_surface_width(cw->buf)),
                                              MIN(espix_surface_height(s), espix_surface_height(cw->buf)));
        win_begin(cw);
        if (s == cw->buf) {
            /* The surface the window shows already: nothing to copy. */
        } else if (w == 0) {
            (void)espix_surface_scale(cw->buf, s);
        } else if (!rect_empty(r)) {
            espix_surface_blit(cw->buf, r.x, r.y,
                               espix_surface_pixels((espix_surface_t *)s) + (size_t)r.y * sw + r.x,
                               r.w, r.h, sw);
        }
        win_end(cw, r);
        return true;
    }
    if ((c = espix_display_canvas()) == NULL) {
        return false;
    }
    gfx_canvas_take(c);
    if (w == 0) {
        espix_canvas_scale_surface(c, s);
    } else {
        espix_canvas_blit_surface_rect(c, 0, 0, s, (espix_rect_t){ x, y, w, h });
    }
    const uint32_t seq = espix_canvas_seq(c);
    gfx_canvas_give(c);
    frame_owe(g, seq);
    return true;
}

void espix_gfx_present_surface_rect(espix_gfx_t *g, const espix_gfx_surface_t *s, int x, int y, int w, int h)
{
    if (s != NULL && w > 0 && h > 0) {
        (void)espix_gfx_present_rect_of(g, s->s, x, y, w, h);
    }
}

bool espix_gfx_attach_of(espix_gfx_t *g, espix_surface_t *s, int x, int y, int w, int h)
{
    if (g == NULL || !g->open || s == NULL) {
        return false;
    }
    if (g->win == NULL || espix_surface_format(s) != ESPIX_FMT_RGB565) {
        return espix_gfx_present_rect_of(g, s, x, y, w, h);     /* the screen, or a format the WM cannot composite */
    }
    win_attach(g->win, s, (w == 0) ? (espix_rect_t){ 0, 0, INT16_MAX, INT16_MAX } : (espix_rect_t){ x, y, w, h });
    return true;
}

void espix_gfx_attach(espix_gfx_t *g, const espix_gfx_surface_t *s, int x, int y, int w, int h)
{
    if (s != NULL) {
        (void)espix_gfx_attach_of(g, s->s, x, y, w, h);
    }
}

void espix_gfx_size(espix_gfx_t *g, int *w, int *h)
{
    espix_canvas_t *c = espix_display_canvas();

    *w = *h = 0;
    if (g != NULL && g->win != NULL) {
        taskENTER_CRITICAL(&s_win_mux);
        const espix_surface_t *b = (g->win->next_buf != NULL) ? g->win->next_buf : g->win->buf;
        taskEXIT_CRITICAL(&s_win_mux);
        *w = espix_surface_width(b);
        *h = espix_surface_height(b);
    } else if (c != NULL) {
        *w = espix_canvas_width(c);
        *h = espix_canvas_height(c);
    }
}

int espix_gfx_event_fd(espix_gfx_t *g)
{
    espix_um_thread_t *const t = espix_posix_thread_of(espix_proc_self());

    /* The screen's handle may be another app's by now, and the number one of its descriptors. */
    if (g == NULL || !g->open || t == NULL || g->owner != espix_proc_self_pid()) {
        return -1;
    }
    if (g->events_fd < 0) {
        const int kfd = espix_kpipe_fd(&g->events);
        const int32_t fd = (kfd >= 0) ? um_fd_add(t->proc, kfd, true) : -1;
        g->events_fd = (fd >= 0) ? (int)fd : -1;
    }
    return g->events_fd;
}

bool espix_gfx_poll_event(espix_gfx_t *g, espix_input_event_t *ev)
{
    struct espix_input u;

    if (g == NULL || ev == NULL || !espix_kpipe_get(&g->events, &u, sizeof(u))) {
        return false;
    }
    *ev = (espix_input_event_t){
        .kind = (espix_input_kind_t)u.kind, .x = u.x, .y = u.y,
        .buttons = (uint8_t)u.buttons, .keysym = u.keysym, .down = u.down != 0,
    };
    return true;
}

static esp_elf_symbol_table_t s_gfx_syms[] = {
    ESP_ELFSYM_EXPORT(espix_gfx_open),
    ESP_ELFSYM_EXPORT(espix_gfx_open_mode),
    ESP_ELFSYM_EXPORT(espix_gfx_open_window),
    ESP_ELFSYM_EXPORT(espix_gfx_is_window),
    ESP_ELFSYM_EXPORT(espix_gfx_size_hints),
    ESP_ELFSYM_EXPORT(espix_gfx_close),
    ESP_ELFSYM_EXPORT(espix_gfx_lock),
    ESP_ELFSYM_EXPORT(espix_gfx_present),
    ESP_ELFSYM_EXPORT(espix_gfx_present_rect),
    ESP_ELFSYM_EXPORT(espix_gfx_unlock),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_new),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_new_fmt),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_format),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_free),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_lock),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_unlock),
    ESP_ELFSYM_EXPORT(espix_gfx_surface_pic),
    ESP_ELFSYM_EXPORT(espix_draw),
    ESP_ELFSYM_EXPORT(espix_draw_soft),
    ESP_ELFSYM_EXPORT(espix_gfx_present_surface),
    ESP_ELFSYM_EXPORT(espix_gfx_present_surface_rect),
    ESP_ELFSYM_EXPORT(espix_gfx_attach),
    ESP_ELFSYM_EXPORT(espix_gfx_poll_event),
    ESP_ELFSYM_EXPORT(espix_gfx_event_fd),
    /* A key arrives as a keysym; this is how an app turns it into a character. */
    ESP_ELFSYM_EXPORT(espix_keysym_char),
    ESP_ELFSYM_END
};

void espix_proc_abi_gfx_register(void)
{
    s_win_lock = xSemaphoreCreateMutex();
    espix_display_set_taken_hook(gfx_taken);
    if (esp_elf_register_symbol(s_gfx_syms) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "could not publish the graphics symbols to apps");
        return;
    }
    espix_klog(ESPIX_KLOG_INFO, TAG, "graphics and input published to apps");
}
