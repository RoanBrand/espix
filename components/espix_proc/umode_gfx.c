/*
 * A U-mode app's screen, surfaces and audio streams (docs/USER-MODE.md): what an
 * M-mode app calls through espix_gfx.h and espix_audio.h, as syscalls on handles
 * its process holds. A surface's pixels are lent to the app, so it draws where
 * the PPA reads.
 */
#include "sdkconfig.h"

#if CONFIG_ESPIX_UMODE

#include <errno.h>
#include <stdint.h>
#include <sys/param.h>

#include "esp_heap_caps.h"
#include "riscv/encoding.h"

#include "espix_audio.h"
#include "espix_display.h"
#include "espix_draw.h"
#include "espix_gfx.h"
#include "espix_gfx_wm.h"
#include "espix_posix.h"
#include "espix_proc_priv.h"
#include "espix_umode.h"
#include "umode_sys.h"

#define PG 4096u

/* Different sources in one call of gfx_draw; libespix cuts its lists to it. */
#define ESPIX_GFX_SOURCES 8

/* A write's wait for room in the ring between looks for a signal, and its whole wait, as an M-mode write's. */
#define AUDIO_WAIT_MS  50
#define AUDIO_GIVE_UP_MS 1000

/* ------------------------------------------------------------------ */
/* Handles                                                             */
/* ------------------------------------------------------------------ */

static void surface_release(void *s)
{
    espix_surface_free(s);
}

/* The object behind a handle whose last reference has gone. */
static void obj_end(espix_um_proc_t *p, const espix_um_obj_t *o)
{
    if (o->kind == ESPIX_UM_OBJ_SURFACE) {
        /* Freed once no kernel call still holds a pointer into its pixels. */
        espix_um_unmap_lent(p->as, o->va, surface_release, o->obj);
    } else if (o->kind == ESPIX_UM_OBJ_AUDIO) {
        (void)espix_audio_stream_close(o->obj);
    } else if (o->kind == ESPIX_UM_OBJ_GFX) {
        espix_gfx_close(o->obj);
    }
}

/* Handle h's place, NULL when its block was never made. Under the lock. */
static espix_um_obj_t *obj_at(const espix_um_proc_t *p, uint32_t h)
{
    espix_um_obj_t *const block = (h < ESPIX_UM_OBJ_BLOCKS * ESPIX_UM_OBJ_BLOCK) ? p->objs[h / ESPIX_UM_OBJ_BLOCK] : NULL;

    return (block != NULL) ? &block[h % ESPIX_UM_OBJ_BLOCK] : NULL;
}

/* A handle for obj, or -EMFILE. */
static int32_t obj_add(espix_um_proc_t *p, uint8_t kind, void *obj, uint32_t va)
{
    int32_t h = -EMFILE;
    xSemaphoreTake(p->lock, portMAX_DELAY);
    for (int i = 0; i < ESPIX_UM_OBJ_BLOCKS * ESPIX_UM_OBJ_BLOCK; i++) {
        espix_um_obj_t **const block = &p->objs[i / ESPIX_UM_OBJ_BLOCK];
        if (*block == NULL && (*block = heap_caps_calloc(ESPIX_UM_OBJ_BLOCK, sizeof(**block), MALLOC_CAP_SPIRAM)) == NULL) {
            h = -ENOMEM;
            break;
        }
        espix_um_obj_t *const o = &(*block)[i % ESPIX_UM_OBJ_BLOCK];
        if (o->kind == ESPIX_UM_OBJ_FREE) {
            *o = (espix_um_obj_t){ .kind = kind, .refs = 1, .obj = obj, .va = va };
            h = i;
            break;
        }
    }
    xSemaphoreGive(p->lock);
    return h;
}

/* Handle h's object if it is of kind, with a reference for the caller to put back. */
static espix_um_obj_t *obj_get(espix_um_proc_t *p, uint32_t h, uint8_t kind)
{
    xSemaphoreTake(p->lock, portMAX_DELAY);
    espix_um_obj_t *o = obj_at(p, h);
    if (o != NULL && o->kind == kind && !o->closed) {
        o->refs++;
    } else {
        o = NULL;
    }
    xSemaphoreGive(p->lock);
    return o;
}

static void obj_put(espix_um_proc_t *p, espix_um_obj_t *o)
{
    espix_um_obj_t last = { 0 };
    xSemaphoreTake(p->lock, portMAX_DELAY);
    if (--o->refs == 0) {
        last = *o;
        *o = (espix_um_obj_t){ 0 };
    }
    xSemaphoreGive(p->lock);
    if (last.kind != ESPIX_UM_OBJ_FREE) {
        obj_end(p, &last);
    }
}

/* The handle goes now; its object when the calls using it have returned. */
static int32_t obj_close(espix_um_proc_t *p, uint32_t h, uint8_t kind)
{
    espix_um_obj_t *o = obj_get(p, h, kind);
    if (o == NULL) {
        return -EBADF;
    }
    xSemaphoreTake(p->lock, portMAX_DELAY);
    const bool first = !o->closed;
    o->closed = true;
    if (first) {
        o->refs--;      /* the handle's own */
    }
    xSemaphoreGive(p->lock);
    obj_put(p, o);
    return first ? 0 : -EBADF;
}

void espix_um_objs_release(espix_um_proc_t *p)
{
    for (int b = 0; b < ESPIX_UM_OBJ_BLOCKS; b++) {
        espix_um_obj_t *const block = p->objs[b];
        p->objs[b] = NULL;
        for (int i = 0; block != NULL && i < ESPIX_UM_OBJ_BLOCK; i++) {
            if (block[i].kind != ESPIX_UM_OBJ_FREE) {
                obj_end(p, &block[i]);
            }
        }
        heap_caps_free(block);
    }
}

/* ------------------------------------------------------------------ */
/* Screens and windows                                                 */
/* ------------------------------------------------------------------ */

static int32_t gfx_add(espix_um_proc_t *p, espix_gfx_t *g)
{
    if (g == NULL) {
        return (espix_display_canvas() == NULL) ? -ENODEV : -EBUSY;
    }
    const int32_t h = obj_add(p, ESPIX_UM_OBJ_GFX, g, 0);
    if (h < 0) {
        espix_gfx_close(g);
    }
    return h;
}

int32_t um_sys_gfx_open(um_call_t *c)
{
    return gfx_add(c->p, espix_gfx_open_mode((int)c->a[0], (int)c->a[1]));
}

int32_t um_sys_gfx_window(um_call_t *c)
{
    char title[ESPIX_GFX_TITLE_MAX];
    if (c->a[0] != 0 && espix_um_strin(c->p->as, title, c->a[0], sizeof(title)) < 0) {
        return -EFAULT;
    }
    espix_gfx_t  *g = espix_gfx_open_window((c->a[0] != 0) ? title : NULL, (int)c->a[1], (int)c->a[2], c->a[3]);
    const bool    w = espix_gfx_is_window(g);
    const int32_t h = gfx_add(c->p, g);
    return (h >= 0 && w) ? (h | ESPIX_SYS_GFX_WINDOWED) : h;
}

int32_t um_sys_gfx_hints(um_call_t *c)
{
    espix_um_obj_t *o = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_GFX);
    if (o == NULL) {
        return -EBADF;
    }
    espix_gfx_size_hints(o->obj, (int)c->a[1], (int)c->a[2], (int)c->a[3], (int)c->a[4]);
    obj_put(c->p, o);
    return 0;
}

int32_t um_sys_gfx_close(um_call_t *c)
{
    return obj_close(c->p, c->a[0], ESPIX_UM_OBJ_GFX);
}

static int32_t gfx_surface(um_call_t *c, espix_fmt_t fmt)
{
    int w = (int)c->a[0], h = (int)c->a[1];
    if (w == 0 && h == 0) {
        espix_um_obj_t *o = obj_get(c->p, c->a[3], ESPIX_UM_OBJ_GFX);
        if (o == NULL) {
            return -EBADF;
        }
        espix_gfx_size(o->obj, &w, &h);
        obj_put(c->p, o);
        if (w == 0) {
            return -ENODEV;
        }
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return -EINVAL;
    }
    espix_surface_t *s = espix_surface_new_aligned_fmt(w, h, fmt, PG);
    if (s == NULL) {
        return -ENOMEM;
    }
    const uint32_t va = espix_um_map_lent(c->p->as, espix_surface_pixels(s),
                                          (size_t)w * h * espix_fmt_bpp(fmt), PTE_R | PTE_W);
    if (va == 0) {
        espix_surface_free(s);
        return -ENOMEM;
    }
    const int32_t hd = obj_add(c->p, ESPIX_UM_OBJ_SURFACE, s, va);
    if (hd < 0) {
        espix_um_unmap_lent(c->p->as, va, surface_release, s);
        return hd;
    }
    const struct espix_gfx_fb fb = { .w = w, .h = h, .stride = w, .pixels = va };
    const int32_t r = espix_um_copyout(c->p->as, c->a[2], &fb, sizeof(fb));
    if (r < 0) {
        obj_close(c->p, (uint32_t)hd, ESPIX_UM_OBJ_SURFACE);
        return r;
    }
    return hd;
}

int32_t um_sys_gfx_surface(um_call_t *c)
{
    return gfx_surface(c, ESPIX_FMT_RGB565);
}

int32_t um_sys_gfx_surface_fmt(um_call_t *c)
{
    if (c->a[4] > ESPIX_FMT_A8) {
        return -EINVAL;
    }
    return gfx_surface(c, (espix_fmt_t)c->a[4]);
}

int32_t um_sys_gfx_free(um_call_t *c)
{
    return obj_close(c->p, c->a[0], ESPIX_UM_OBJ_SURFACE);
}

int32_t um_sys_gfx_present(um_call_t *c)
{
    espix_um_obj_t *g = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_GFX);
    if (g == NULL) {
        return -EBADF;
    }
    espix_um_obj_t *o = obj_get(c->p, c->a[1], ESPIX_UM_OBJ_SURFACE);
    if (o == NULL) {
        obj_put(c->p, g);
        return -EBADF;
    }
    const bool ok = espix_gfx_present_rect_of(g->obj, o->obj, (int)c->a[2], (int)c->a[3], (int)c->a[4], (int)c->a[5]);
    obj_put(c->p, o);
    obj_put(c->p, g);
    return ok ? 0 : -ENODEV;
}

int32_t um_sys_gfx_attach(um_call_t *c)
{
    espix_um_obj_t *g = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_GFX);
    if (g == NULL) {
        return -EBADF;
    }
    espix_um_obj_t *o = obj_get(c->p, c->a[1], ESPIX_UM_OBJ_SURFACE);
    if (o == NULL) {
        obj_put(c->p, g);
        return -EBADF;
    }
    const bool ok = espix_gfx_attach_of(g->obj, o->obj, (int)c->a[2], (int)c->a[3], (int)c->a[4], (int)c->a[5]);
    obj_put(c->p, o);
    obj_put(c->p, g);
    return ok ? 0 : -ENODEV;
}

static espix_pic_t pic_of(espix_surface_t *s)
{
    const int w = espix_surface_width(s);

    return (espix_pic_t){ .px = espix_surface_pixels(s), .w = w, .h = espix_surface_height(s), .stride = w, .fmt = espix_surface_format(s) };
}

int32_t um_sys_gfx_draw(um_call_t *c)
{
    const int n = (int)c->a[2];
    if (n <= 0 || n > ESPIX_GFX_OPS) {
        return -EINVAL;
    }
    struct espix_gfx_op ops[ESPIX_GFX_OPS / 4];     /* a few at a time: it is on the call's stack */
    espix_um_obj_t     *held[ESPIX_GFX_SOURCES + 1];
    espix_pic_t         pics[ESPIX_GFX_SOURCES + 1];
    int32_t             handle[ESPIX_GFX_SOURCES + 1];
    int                 nheld = 0;
    int32_t             r = 0;
    espix_draw_t *const jobs = heap_caps_malloc((size_t)n * sizeof(*jobs), MALLOC_CAP_SPIRAM);

    if (jobs == NULL) {
        return -ENOMEM;
    }
    if ((held[0] = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_SURFACE)) == NULL) {
        r = -EBADF;
        goto out;
    }
    pics[0] = pic_of(held[0]->obj);
    handle[0] = (int32_t)c->a[0];
    nheld = 1;
    for (int i = 0; i < n && r == 0; i++) {
        const int at = i % (int)(sizeof(ops) / sizeof(ops[0]));
        if (at == 0) {
            r = espix_um_copyin(c->p->as, ops, c->a[1] + (uint32_t)i * sizeof(ops[0]), (size_t)MIN(n - i, (int)(sizeof(ops) / sizeof(ops[0]))) * sizeof(ops[0]));
            if (r < 0) {
                break;
            }
        }
        const struct espix_gfx_op *const o = &ops[at];
        int from = 0;
        for (from = 0; from < nheld && handle[from] != o->src; from++) {
        }
        if (o->src >= 0 && from == nheld) {
            if (nheld > ESPIX_GFX_SOURCES) {
                r = -E2BIG;
            } else if ((held[nheld] = obj_get(c->p, (uint32_t)o->src, ESPIX_UM_OBJ_SURFACE)) == NULL) {
                r = -EBADF;
            } else {
                pics[nheld] = pic_of(held[nheld]->obj);
                handle[nheld++] = o->src;
            }
        }
        if (r == 0) {
            jobs[i] = (espix_draw_t){
                .op = o->op, .alpha = o->alpha, .flags = o->flags, .color = o->color, .src = (o->src >= 0) ? &pics[from] : NULL,
                .to = { o->to[0], o->to[1], o->to[2], o->to[3] }, .from = { o->from[0], o->from[1], o->from[2], o->from[3] },
            };
        }
    }
    if (r == 0) {
        r = espix_draw_hw(&pics[0], jobs, n);
    }
out:
    while (nheld > 0) {
        obj_put(c->p, held[--nheld]);
    }
    heap_caps_free(jobs);
    return r;
}

int32_t um_sys_gfx_events(um_call_t *c)
{
    espix_um_obj_t *g = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_GFX);
    if (g == NULL) {
        return -EBADF;
    }
    const int fd = espix_gfx_event_fd(g->obj);
    obj_put(c->p, g);
    return (fd >= 0) ? fd : -EMFILE;
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

int32_t um_sys_audio_open(um_call_t *c)
{
    struct espix_audio_fmt f;
    const int32_t r = espix_um_copyin(c->p->as, &f, c->a[0], sizeof(f));
    if (r < 0) {
        return r;
    }
    if (f.channels == 0 || f.channels > 2 || f.bits != 16) {
        return -EINVAL;
    }
    const espix_audio_format_t fmt = { .rate = f.rate, .channels = (uint8_t)f.channels, .bits = (uint8_t)f.bits };
    espix_audio_stream_t *st = espix_audio_stream_open(&fmt);
    if (st == NULL) {
        return -ENODEV;
    }
    espix_audio_stream_disown(st);
    const int32_t h = obj_add(c->p, ESPIX_UM_OBJ_AUDIO, st, 0);
    if (h < 0) {
        (void)espix_audio_stream_close(st);
    }
    return h;
}

/* What the ring takes, waiting while it takes nothing; a short count as an M-mode write's, which the app loops on. */
int32_t um_sys_audio_write(um_call_t *c)
{
    espix_um_obj_t *o = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_AUDIO);
    if (o == NULL) {
        return -EBADF;
    }
    const uint32_t uva = c->a[1], len = c->a[2];
    uint32_t done = 0, waited = 0;
    int32_t r = 0;
    while (done < len) {
        const uint32_t va = uva + done;
        const void *k = espix_um_user_pin(c->p->as, va, PTE_R);
        if (k == NULL) {
            r = -EFAULT;
            break;
        }
        const uint32_t want = MIN(len - done, PG - (va & (PG - 1)));
        const size_t put = espix_audio_stream_write_ms(o->obj, k, want, AUDIO_WAIT_MS);
        espix_um_user_unpin(c->p->as);
        done += put;
        if (put == want) {
            continue;
        }
        if (done > 0) {
            break;
        }
        if (espix_sigcheck_mask() != 0) {
            r = -EINTR;
            break;
        }
        if ((waited += AUDIO_WAIT_MS) >= AUDIO_GIVE_UP_MS) {
            break;
        }
    }
    obj_put(c->p, o);
    return (done > 0) ? (int32_t)done : r;
}

int32_t um_sys_audio_ctl(um_call_t *c)
{
    espix_um_obj_t *o = obj_get(c->p, c->a[0], ESPIX_UM_OBJ_AUDIO);
    if (o == NULL) {
        return -EBADF;
    }
    int32_t r;
    switch (c->a[1]) {
    case ESPIX_AUDIO_VOLUME:
        r = (espix_audio_stream_volume(o->obj, (int)c->a[2]) == ESP_OK) ? 0 : -EINVAL;
        break;
    case ESPIX_AUDIO_MUTE:
        r = (espix_audio_stream_mute(o->obj, c->a[2] != 0) == ESP_OK) ? 0 : -EINVAL;
        break;
    case ESPIX_AUDIO_QUEUED:
        r = (int32_t)MIN(espix_audio_stream_queued_us(o->obj), (uint32_t)INT32_MAX);
        break;
    default:
        r = -EINVAL;
        break;
    }
    obj_put(c->p, o);
    return r;
}

int32_t um_sys_audio_close(um_call_t *c)
{
    return obj_close(c->p, c->a[0], ESPIX_UM_OBJ_AUDIO);
}

#endif /* CONFIG_ESPIX_UMODE */
