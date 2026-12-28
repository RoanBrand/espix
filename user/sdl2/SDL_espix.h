/* What the espix backends share. */
#pragma once

#include "SDL_video.h"

#include "espix_draw.h"

/* The pixels a window shows next; false while it has none (SDL_espixvideo.c). */
SDL_bool ESPIX_WindowPic(SDL_Window *window, espix_pic_t *pic);
