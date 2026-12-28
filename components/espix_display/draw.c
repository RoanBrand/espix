/* Which draws a list: the processor or the hardware (espix_draw.h). Built into the kernel and into libespix. */
#include "espix_draw.h"

/*
 * What each takes, measured on the S31 (display bench): a list's start, a job's share of it, a start
 * of the scaler, and a pixel. A chip without the hardware does not get this far.
 */
#define LIST_NS  (75 * 1000)
#define JOB_NS   3000
#define SCALE_NS (45 * 1000)

typedef struct {
    int soft, hard;         /* nanoseconds a pixel */
} cost_t;

/* A blend that has to look at what is under it. */
static bool mixes(const espix_draw_t *j)
{
    return j->op == ESPIX_DRAW_BLEND && (j->alpha < 255 || j->src->fmt == ESPIX_FMT_ARGB8888 || espix_fmt_bpp(j->src->fmt) == 1);
}

static bool plain(const espix_draw_t *j)
{
    return j->op == ESPIX_DRAW_FILL || (j->to.w == j->from.w && j->to.h == j->from.h && (j->flags & ESPIX_DRAW_TURN) == 0);
}

static cost_t cost_of(const espix_pic_t *dst, const espix_draw_t *j)
{
    const bool wide = dst->fmt != ESPIX_FMT_RGB565;

    if (j->op == ESPIX_DRAW_FILL) {
        return ((j->color >> 24) == 255 && j->alpha == 255) ? (cost_t){ wide ? 36 : 19, 10 } : (cost_t){ wide ? 130 : 68, 29 };
    }
    return mixes(j)                  ? (cost_t){ wide ? 250 : (j->src->fmt == ESPIX_FMT_A8) ? 105 : 185, wide ? 40 : 31 }
         : !plain(j)                 ? (cost_t){ 180, 25 }
         : (j->src->fmt == dst->fmt) ? (cost_t){ wide ? 70 : 41, wide ? 26 : 13 }
                                     : (cost_t){ wide ? 140 : 90, 29 };
}

/* The scaler's starts for one side: it goes by sixteenths, and what is between them takes a few (draw_hw.c). */
static int starts(int from, int to)
{
    const int k = to * 16 / from;
    const int parts = (from + 255) / 256;

    return (from * k == to * 16) ? 1 : (parts < 5) ? 2 * parts + 1 : 11;
}

static int64_t scale_ns(const espix_draw_t *j)
{
    const bool swap = (j->flags & ESPIX_DRAW_EXCHANGE) != 0;

    return (int64_t)SCALE_NS * starts(j->from.w, swap ? j->to.h : j->to.w) * starts(j->from.h, swap ? j->to.w : j->to.h);
}

/* A job the hardware can do; one it scales or turns by itself also has to be large enough to be worth it. */
static bool suits(const espix_pic_t *dst, const espix_draw_t *j)
{
    if (j->op == ESPIX_DRAW_FILL) {
        return true;
    }
    if (j->src == NULL || !espix_draw_hw_reaches(j->src) || j->src->px == dst->px) {
        return false;
    }
    if (plain(j)) {
        return true;
    }
    return !mixes(j) && !(j->flags & ESPIX_DRAW_NEAREST) && espix_fmt_bpp(j->src->fmt) > 1 && j->from.w >= 16 && j->from.h >= 16 && j->to.x >= 0 && j->to.y >= 0
        && j->to.x + j->to.w <= dst->w && j->to.y + j->to.h <= dst->h && (int64_t)j->to.w * j->to.h * 155 > scale_ns(j);
}

/* The hardware saves time on these jobs, all of which suit it. */
static bool pays(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    int64_t gain = -LIST_NS;

    for (int i = 0; i < n && gain <= 0; i++) {
        const cost_t c = cost_of(dst, &jobs[i]);
        gain += (int64_t)jobs[i].to.w * jobs[i].to.h * (c.soft - c.hard) - (plain(&jobs[i]) ? JOB_NS : scale_ns(&jobs[i]));
    }
    return gain > 0;
}

bool espix_draw(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    const bool here = espix_draw_hw_reaches(dst);
    bool       hw   = false;

    /* In runs of what suits the hardware and what does not. */
    for (int i = 0, end; i < n; i = end) {
        const bool can = here && suits(dst, &jobs[i]);
        for (end = i + 1; end < n && (here && suits(dst, &jobs[end])) == can; end++) {
        }
        if (can && pays(dst, &jobs[i], end - i)) {
            const int done = espix_draw_hw(dst, &jobs[i], end - i);
            hw = hw || done > 0;
            if (done < end - i) {
                i  += done;
                end = i + 1;        /* that one in software, and on from there */
            } else {
                continue;
            }
        }
        espix_draw_soft(dst, &jobs[i], end - i);
    }
    return hw;
}
