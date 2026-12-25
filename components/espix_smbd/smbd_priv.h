/* Internal to espix_smbd: who may log in (smbpasswd.c) and how Windows finds it (wsd.c), for the server (smbd.c). */
#pragma once

#include <stdbool.h>
#include <sys/select.h>

#include "espix_auth.h"

/* "ntlm:" and the hash in hex, which libsmb2 takes for a password. */
#define SMBD_SECRET_LEN (5 + 32 + 1)

/* The account behind an SMB login, and its secret. False for a name that has no SMB password. */
bool smbd_passwd_find(const char *user, espix_user_t *account, char secret[SMBD_SECRET_LEN]);
/* Whether anybody has one. */
bool smbd_passwd_any(void);

/* Be found by Windows under this name, until stopped; both do nothing twice. */
void smbd_wsd_start(const char *host);
void smbd_wsd_stop(void);
/* Around the server's select(): add what to wait for (true: for two seconds at most), then serve it. */
bool smbd_wsd_fds(fd_set *rfds, int *maxfd);
void smbd_wsd_serve(const fd_set *rfds);
