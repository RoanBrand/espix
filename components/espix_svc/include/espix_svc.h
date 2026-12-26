#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "espix_proc.h"

/*
 * espix_svc -- init: what runs unattended, by systemd's rules.
 *
 * A unit is a file in /etc/systemd/system, or one of the kernel's own in
 * /lib/systemd/system. A .service is a program espix starts and keeps running,
 * independent of any login; a .timer starts one on a schedule. See
 * docs/SERVICES.md for the keys.
 */

#define ESPIX_SVC_NAME_MAX 64           /* with its ".service" */

typedef enum {
    ESPIX_SVC_INACTIVE = 0,
    ESPIX_SVC_STARTING,         /* a oneshot or what comes before a service runs, or one has yet to say it is up */
    ESPIX_SVC_ACTIVE,           /* its process runs; a timer waits */
    ESPIX_SVC_EXITED,           /* active without a process: RemainAfterExit= */
    ESPIX_SVC_STOPPING,
    ESPIX_SVC_RESTARTING,       /* ended, and waits out its restart delay */
    ESPIX_SVC_FAILED,
} espix_svc_state_t;

typedef struct {
    char              name[ESPIX_SVC_NAME_MAX];
    char              description[80];
    bool              found;            /* its file is there */
    bool              timer;
    bool              etc;              /* its file is in /etc, else the kernel's own */
    bool              install;          /* may be enabled */
    bool              enabled;          /* starts at boot */
    espix_svc_state_t state;
    bool              queued;           /* is to start, once what it waits for has */
    char              waiting[ESPIX_SVC_NAME_MAX];
    char              says[80];         /* what it last said of itself: sd_notify()'s STATUS= */
    const char       *result;           /* "success", "condition", or why it failed, in systemd's words */
    int64_t           since_us;         /* when it came into this state; 0 for never */
    espix_pid_t       pid;              /* its process, or ESPIX_PID_NONE */
    bool              ran;              /* a process of its has ended: */
    int               status;           /* how, as waitpid() has it */
    uint32_t          restarts;
    int64_t           next_us;          /* a timer's next start; 0 for none */
    char              triggers[ESPIX_SVC_NAME_MAX];     /* and what it starts */
} espix_svc_info_t;

/* Read the units and start the supervisor, pid 1, with what is enabled. */
esp_err_t espix_svc_init(void);

/* By place in the list, which is in order of name; false past the end. Or by name. */
bool espix_svc_info(int index, espix_svc_info_t *out);
bool espix_svc_find(const char *name, espix_svc_info_t *out);

/* Asked for here and done by init; ESP_ERR_NOT_FOUND for a unit there is none of. */
esp_err_t espix_svc_start(const char *name);
esp_err_t espix_svc_stop(const char *name);
esp_err_t espix_svc_restart(const char *name);

/* Wait until nothing asked of the unit is left to do. False when the caller was signalled first. */
bool espix_svc_wait(const char *name, espix_svc_info_t *out);

/* Whether it starts at boot. ESP_ERR_NOT_SUPPORTED for one with no [Install] section. */
esp_err_t espix_svc_enable(const char *name, bool on);

/* Read the files again. What runs goes on running. */
void espix_svc_reload(void);

/*
 * After a boot that crashed only sshd is started, so that one bad unit is not a
 * boot loop: safe mode, as systemd's rescue mode. This starts the rest.
 */
bool espix_svc_safe_mode(void);
void espix_svc_default(void);
