/*
 * smbd -- the SMB2/3 file server.
 *
 * One share: the root is /etc/smb.conf's `path` (default /home) and its name
 * `share` (default home). An account logs in with the password `smbpasswd` gave
 * it, and guests only with `guest ok=yes`. Everyone's files are their own.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_SMBPASSWD_PATH "/etc/smbpasswd"

/* Serve until keep_going() returns false, then stop cleanly. */
esp_err_t espix_smbd_run(bool (*keep_going)(void));

/* The share as configured, for a status line or a log message. */
const char *espix_smbd_share(void);
const char *espix_smbd_path(void);

/* Give an account its SMB password, or take it away; a server that runs sees it at the next login.
 * ESP_ERR_NOT_FOUND: no such account, or it had none. */
esp_err_t espix_smbd_passwd_set(const char *user, const char *password);
esp_err_t espix_smbd_passwd_remove(const char *user);

#ifdef __cplusplus
}
#endif
