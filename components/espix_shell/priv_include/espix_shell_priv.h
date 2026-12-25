/* Internal to the espix_shell component. */
#pragma once

#include "esp_err.h"

/* The on-screen console, as the display service starts and stops it: canvas_console.c. */
esp_err_t espix_console_canvas_start(void);
void      espix_console_canvas_stop(void);
