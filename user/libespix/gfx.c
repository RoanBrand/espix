/*
 * espix_gfx.h as syscalls. A surface's pixels are mapped into the app; the
 * screen's own lock is a surface the screen's size, copied to it on present.
 */
#include <pthread.h>
#include <stdlib.h>

#include "espix_draw.h"
#include "espix_gfx.h"
#include "sys.h"

struct espix_gfx {
    long                 handle;
    bool                 window;
    bool                 resized;       /* the window's size changed: a new screen surface */
    long                 events;        /* the descriptor its events come on, or 0 before it is asked for */
    espix_gfx_surface_t *screen;
};

struct espix_gfx_surface {
    long            handle;
    espix_gfx_fb_t  fb;
    espix_fmt_t     fmt;
    pthread_mutex_t lock;
};

static espix_gfx_t *gfx_new(long r)
{
    if (r < 0) {
        return NULL;
    }
    espix_gfx_t *g = calloc(1, sizeof(*g));
    if (g == NULL) {
        espix_sys1(ESPIX_SYS_GFX_CLOSE, r & ~ESPIX_SYS_GFX_WINDOWED);
        return NULL;
    }
    g->handle = r & ~ESPIX_SYS_GFX_WINDOWED;
    g->window = (r & ESPIX_SYS_GFX_WINDOWED) != 0;
    return g;
}

espix_gfx_t *espix_gfx_open_mode(int full_w, int full_h)
{
    return gfx_new(espix_ret(espix_sys2(ESPIX_SYS_GFX_OPEN, full_w, full_h)));
}

/* In a window the screen surface is the content's size, and present copies into the window. */
espix_gfx_t *espix_gfx_open_window(const char *title, int w, int h, unsigned flags)
{
    return gfx_new(espix_ret(espix_sys4(ESPIX_SYS_GFX_WINDOW, title, w, h, flags)));
}

void espix_gfx_size_hints(espix_gfx_t *g, int min_w, int min_h, int max_w, int max_h)
{
    if (espix_gfx_is_window(g)) {
        (void)espix_sys5(ESPIX_SYS_GFX_HINTS, g->handle, min_w, min_h, max_w, max_h);
    }
}

bool espix_gfx_is_window(const espix_gfx_t *g)
{
    return g != NULL && g->window;
}

espix_gfx_t *espix_gfx_open(void)
{
    return espix_gfx_open_mode(0, 0);
}

void espix_gfx_close(espix_gfx_t *g)
{
    if (g == NULL) {
        return;
    }
    espix_gfx_surface_free(g->screen);
    espix_sys1(ESPIX_SYS_GFX_CLOSE, g->handle);
    free(g);
}

static espix_gfx_surface_t *surface_new(int w, int h, long gfx, espix_fmt_t fmt)
{
    espix_gfx_surface_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    struct espix_gfx_fb fb;
    s->handle = espix_ret((fmt == ESPIX_FMT_RGB565)
                          ? espix_sys4(ESPIX_SYS_GFX_SURFACE, w, h, &fb, gfx)
                          : espix_sys5(ESPIX_SYS_GFX_SURFACE_FMT, w, h, &fb, gfx, fmt));
    if (s->handle < 0) {
        free(s);
        return NULL;
    }
    s->fb  = (espix_gfx_fb_t){ fb.w, fb.h, fb.stride, (uint16_t *)fb.pixels };
    s->fmt = fmt;
    pthread_mutex_init(&s->lock, NULL);
    return s;
}

espix_gfx_fb_t espix_gfx_lock(espix_gfx_t *g)
{
    if (g != NULL && g->resized) {
        g->resized = false;
        espix_gfx_surface_free(g->screen);
        g->screen = NULL;
    }
    if (g == NULL || (g->screen == NULL && (g->screen = surface_new(0, 0, g->handle, ESPIX_FMT_RGB565)) == NULL)) {
        return (espix_gfx_fb_t){ 0, 0, 0, NULL };
    }
    return espix_gfx_surface_lock(g->screen);
}

void espix_gfx_present_rect(espix_gfx_t *g, int x, int y, int w, int h)
{
    if (g == NULL || g->screen == NULL || w <= 0 || h <= 0) {
        return;
    }
    espix_sys6(ESPIX_SYS_GFX_PRESENT, g->handle, g->screen->handle, x, y, w, h);
    pthread_mutex_unlock(&g->screen->lock);
}

void espix_gfx_present(espix_gfx_t *g)
{
    if (g != NULL && g->screen != NULL) {
        espix_gfx_present_rect(g, 0, 0, g->screen->fb.w, g->screen->fb.h);
    }
}

void espix_gfx_unlock(espix_gfx_t *g)
{
    if (g != NULL && g->screen != NULL) {
        pthread_mutex_unlock(&g->screen->lock);
    }
}

espix_gfx_surface_t *espix_gfx_surface_new(int w, int h)
{
    return espix_gfx_surface_new_fmt(w, h, ESPIX_FMT_RGB565);
}

espix_gfx_surface_t *espix_gfx_surface_new_fmt(int w, int h, espix_fmt_t fmt)
{
    return (w > 0 && h > 0) ? surface_new(w, h, -1, fmt) : NULL;
}

espix_fmt_t espix_gfx_surface_format(const espix_gfx_surface_t *s)
{
    return (s != NULL) ? s->fmt : ESPIX_FMT_RGB565;
}

espix_pic_t espix_gfx_surface_pic(const espix_gfx_surface_t *s)
{
    return (espix_pic_t){
        .px = s->fb.pixels, .w = s->fb.w, .h = s->fb.h, .stride = s->fb.stride, .fmt = s->fmt, .surface = s,
    };
}

/* Different sources the kernel takes in one call. */
#define SOURCES 8

bool espix_draw_hw_reaches(const espix_pic_t *p)
{
    return p->surface != NULL;
}

/* What the call has room for. */
static bool fits(const espix_rect_t *r)
{
    return r->x == (int16_t)r->x && r->y == (int16_t)r->y && r->w == (int16_t)r->w && r->h == (int16_t)r->h;
}

/* In as many calls as it takes. */
int espix_draw_hw(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    struct espix_gfx_op ops[ESPIX_GFX_OPS];
    int                 done = 0;

    while (done < n) {
        long seen[SOURCES];
        int  nseen = 0, k = 0;
        for (; k < ESPIX_GFX_OPS && done + k < n; k++) {
            const espix_draw_t *const j   = &jobs[done + k];
            const long                src = (j->op == ESPIX_DRAW_FILL) ? -1 : j->src->surface->handle;
            int                       at  = 0;
            if (!fits(&j->to) || !fits(&j->from)) {
                break;
            }
            for (; at < nseen && seen[at] != src; at++) {
            }
            if (src >= 0 && at == nseen) {
                if (nseen == SOURCES) {
                    break;
                }
                seen[nseen++] = src;
            }
            ops[k] = (struct espix_gfx_op){
                .op = j->op, .alpha = j->alpha, .flags = j->flags, .color = j->color, .src = src,
                .to = { j->to.x, j->to.y, j->to.w, j->to.h }, .from = { j->from.x, j->from.y, j->from.w, j->from.h },
            };
        }
        const long r = (k > 0) ? espix_sys3(ESPIX_SYS_GFX_DRAW, dst->surface->handle, ops, k) : 0;
        done += (r > 0) ? (int)r : 0;
        if (r < k || k == 0) {
            break;
        }
    }
    return done;
}

void espix_gfx_surface_free(espix_gfx_surface_t *s)
{
    if (s == NULL) {
        return;
    }
    espix_sys1(ESPIX_SYS_GFX_FREE, s->handle);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

espix_gfx_fb_t espix_gfx_surface_lock(espix_gfx_surface_t *s)
{
    if (s == NULL) {
        return (espix_gfx_fb_t){ 0, 0, 0, NULL };
    }
    pthread_mutex_lock(&s->lock);
    return s->fb;
}

void espix_gfx_surface_unlock(espix_gfx_surface_t *s)
{
    if (s != NULL) {
        pthread_mutex_unlock(&s->lock);
    }
}

void espix_gfx_present_surface(espix_gfx_t *g, const espix_gfx_surface_t *s)
{
    if (g != NULL && s != NULL) {
        espix_sys6(ESPIX_SYS_GFX_PRESENT, g->handle, s->handle, 0, 0, 0, 0);
    }
}

/* A rectangle of a surface at the same coordinates: the damage-rect present. */
void espix_gfx_present_surface_rect(espix_gfx_t *g, const espix_gfx_surface_t *s,
                                    int x, int y, int w, int h)
{
    if (g != NULL && s != NULL && w > 0 && h > 0) {
        espix_sys6(ESPIX_SYS_GFX_PRESENT, g->handle, s->handle, x, y, w, h);
    }
}

void espix_gfx_attach(espix_gfx_t *g, const espix_gfx_surface_t *s, int x, int y, int w, int h)
{
    if (g != NULL && s != NULL) {
        espix_sys6(ESPIX_SYS_GFX_ATTACH, g->handle, s->handle, x, y, w, h);
    }
}

int espix_gfx_event_fd(espix_gfx_t *g)
{
    if (g == NULL) {
        return -1;
    }
    if (g->events <= 0) {
        g->events = espix_sys1(ESPIX_SYS_GFX_EVENTS, g->handle);
    }
    return (g->events > 0) ? (int)g->events : -1;
}

bool espix_gfx_poll_event(espix_gfx_t *g, espix_input_event_t *ev)
{
    struct espix_input u;
    const int fd = espix_gfx_event_fd(g);
    if (fd < 0 || ev == NULL || espix_sys3(ESPIX_SYS_READ, fd, &u, sizeof(u)) != sizeof(u)) {
        return false;
    }
    *ev = (espix_input_event_t){
        .kind = (espix_input_kind_t)u.kind, .x = u.x, .y = u.y,
        .buttons = (uint8_t)u.buttons, .keysym = u.keysym, .down = u.down != 0,
    };
    if (ev->kind == ESPIX_INPUT_RESIZE) {
        g->resized = true;
    }
    return true;
}

/* The kernel's own mapping (espix_display). */
char espix_keysym_char(uint32_t ks)
{
    if (ks >= 0x20 && ks <= 0x7E) {
        return (char)ks;
    }
    switch (ks) {
    case 0xFF0D:
    case 0xFF8D: return '\r';
    case 0xFF08: return '\b';
    default:     return 0;
    }
}
