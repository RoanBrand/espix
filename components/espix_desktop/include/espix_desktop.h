/*
 * The desktop: windows, a taskbar and the apps it ships with, built on LVGL and composited
 * by espix's own compositor onto the display service's canvas.
 *
 * A client of the display service, as the on-screen console is: espix_display owns the
 * canvas, the pointer and the backends; this owns what is drawn and claims the screen.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_WINDOW_TITLE_MAX 48

/*
 * Claim the screen with the desktop, or give it back and free everything it holds.
 * Starting twice is harmless. ESP_ERR_INVALID_STATE: there is no canvas to claim.
 */
esp_err_t espix_desktop_start(void);
void      espix_desktop_stop(void);

/* An app by name ("terminal", "files", ...) or a file in whatever opens it. Any task. */
bool espix_desktop_open(const char *what);

/* What is on the screen and where, a line each, for scripts and tests. */
size_t espix_desktop_describe(char *out, size_t len);
/* The focused terminal window's screen as text, for tests; 0 when the focused window is no terminal. */
size_t espix_desktop_text(char *out, size_t len);

/* The screen composited whole, every surface drawn again first if `surfaces`; false when down. */
bool espix_desktop_redraw(bool surfaces);

/* Each window drawn whole a few times in each render mode there is: the fastest, as text. */
size_t espix_desktop_bench(char *out, size_t len);

/* Run fn(arg) on the desktop's task. Never blocks; false when not running or full. */
typedef void (*espix_desktop_fn_t)(void *arg);

bool espix_desktop_post(espix_desktop_fn_t fn, void *arg);

#ifdef __cplusplus
}
#endif
