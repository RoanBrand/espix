/* What tests/app/draw.c needs of the real one. */
#pragma once

#include "espix_draw.h"

typedef struct espix_gfx_surface espix_gfx_surface_t;

espix_gfx_surface_t *espix_gfx_surface_new_fmt(int w, int h, espix_fmt_t fmt);
espix_pic_t          espix_gfx_surface_pic(const espix_gfx_surface_t *s);
void                 espix_gfx_surface_free(espix_gfx_surface_t *s);
