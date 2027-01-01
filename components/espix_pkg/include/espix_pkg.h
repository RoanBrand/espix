/*
 * Packages: Debian's format and index, from signed sources (docs/PACKAGES.md).
 *
 * Every call returns 0, or 1 once it has said what went wrong. One that changes something first
 * finishes, or undoes, what a power cut left half done.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Whoever asked: what to tell it, and how to run a package's script. */
typedef struct {
    void (*say)(void *ctx, const char *text);
    void (*warn)(void *ctx, const char *text);
    bool (*ask)(void *ctx, const char *question);
    bool (*stopping)(void *ctx);
    int  (*run)(void *ctx, int argc, char **argv);      /* its exit status */
    void (*progress)(void *ctx, const char *path, size_t done, size_t total);
    void *ctx;
} espix_pkg_ui_t;

int espix_pkg_update(const espix_pkg_ui_t *ui);
/* Names, or paths of .deb files. `replace` takes over files that are there and no package's. */
int espix_pkg_install(const espix_pkg_ui_t *ui, int n, char *const *what, bool replace);
int espix_pkg_remove(const espix_pkg_ui_t *ui, int n, char *const *names);
int espix_pkg_upgrade(const espix_pkg_ui_t *ui, int n, char *const *names);      /* n == 0: all */

int espix_pkg_list(const espix_pkg_ui_t *ui);
int espix_pkg_search(const espix_pkg_ui_t *ui, const char *text);       /* NULL: everything there is */
int espix_pkg_info(const espix_pkg_ui_t *ui, const char *name);
int espix_pkg_files(const espix_pkg_ui_t *ui, const char *name);

/* At boot, before anything a package brought is started: files that a power cut caught between old and new take their
 * places. Its postinst runs with the next pkg command. */
esp_err_t espix_pkg_init(void);

#ifdef __cplusplus
}
#endif
