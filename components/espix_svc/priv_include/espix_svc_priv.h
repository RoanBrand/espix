/* Internal to espix_svc: what a unit's file says (unit.c), for the supervisor (svc.c). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espix_svc.h"

#define UNIT_ETC_DIR "/etc/systemd/system"
#define UNIT_LIB_DIR "/lib/systemd/system"

typedef enum {
    RESTART_NO,
    RESTART_ON_SUCCESS,
    RESTART_ON_FAILURE,
    RESTART_ON_ABNORMAL,
    RESTART_ALWAYS,
} unit_restart_t;

/* Strings are the unit's own, or NULL. A list of names is separated by blanks, one of commands by newlines. */
typedef struct {
    bool  timer;                /* a .timer, else a .service */
    bool  etc;                  /* from UNIT_ETC_DIR, else the kernel's own */
    bool  install;              /* has an [Install] section: may be enabled */

    char *description;
    char *after, *before, *requires, *wants;
    char *paths;                /* ConditionPathExists=, a line for each */

    bool           oneshot;
    bool           notify;      /* Type=notify: it says itself when it is up */
    bool           notify_all;  /* NotifyAccess=all: or any process of its session */
    bool           remain;      /* RemainAfterExit= */
    char          *exec_pre, *exec_start, *exec_stop;
    char          *user, *group, *dir;
    bool           dynamic;     /* DynamicUser= */
    char          *state;       /* StateDirectory= */
    char          *runtime;     /* RuntimeDirectory= */
    char          *env;         /* NAME=value lines */
    unit_restart_t restart;
    int64_t        restart_us;
    int64_t        restart_max_us;      /* a delay doubles up to this */
    int64_t        start_us;            /* TimeoutStartSec=, 0 for ever */
    int64_t        stop_us;             /* TimeoutStopSec= */
    int64_t        limit_us;            /* StartLimitIntervalSec=, StartLimitBurst= */
    uint32_t       limit_burst;
    uint32_t       success[8];          /* a bit for each exit status that is one */

    char          *timer_unit;          /* Unit=, else the service of the same name */
    int64_t        on_boot_us, on_active_us, on_inactive_us;
} unit_conf_t;

/* Read `name` from /etc, or the kernel's own text of it. False when there is no such unit. */
bool unit_conf_load(const char *name, unit_conf_t *c);
void unit_conf_free(unit_conf_t *c);

/* Every ConditionPathExists= holds, and of those marked '|' at least one; '!' turns one round. */
bool unit_condition_met(const unit_conf_t *c);

/* Every unit there is a file for, once each, NUL after NUL and an empty one last; free() it. */
char *unit_names(void);

bool      unit_enabled(const char *name);
esp_err_t unit_enable(const char *name, bool on);

/* First boot: enable the defaults, or what /etc/units had. Puts the kernel's units in UNIT_LIB_DIR. */
void unit_files_init(void);

/* The next word of *p, its quotes taken off, into `out`; false at the end. */
bool unit_word(const char **p, char *out, size_t len);
/* Whether `name` is in a blank-separated list. */
bool unit_in_list(const char *list, const char *name);

void *svc_calloc(size_t n);         /* PSRAM */
