#include <stdlib.h>

#include "espix_gfx.h"

int cmd_draw(bool spin);
int test_pack(void);

struct espix_gfx_surface {
    espix_pic_t pic;
};

espix_gfx_surface_t *espix_gfx_surface_new_fmt(int w, int h, espix_fmt_t fmt)
{
    espix_gfx_surface_t *s = malloc(sizeof(*s));

    s->pic = (espix_pic_t){ .px = malloc(espix_fmt_size(fmt, w, h)), .w = w, .h = h, .stride = w, .fmt = fmt, .surface = s };
    return s;
}

espix_pic_t espix_gfx_surface_pic(const espix_gfx_surface_t *s)
{
    return s->pic;
}

void espix_gfx_surface_free(espix_gfx_surface_t *s)
{
    free(s->pic.px);
    free(s);
}

int espix_draw_hw(const espix_pic_t *dst, const espix_draw_t *jobs, int n)
{
    (void)dst, (void)jobs, (void)n;
    return 0;
}

bool espix_draw_hw_reaches(const espix_pic_t *p)
{
    (void)p;
    return false;
}

void app_main(void)
{
    exit(cmd_draw(false) + test_pack());
}
