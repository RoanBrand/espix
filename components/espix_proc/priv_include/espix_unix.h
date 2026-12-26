/*
 * Unix sockets (unix.c): the sockets themselves, for the calls in umode_unix.c. Errors are the kernel's, -errno.
 * A socket has one owner, who closes it; no other call may be under way on it by then.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_syscall.h"

#define ESPIX_UNIX_PATH 108     /* sun_path */

typedef struct espix_unix espix_unix_t;

/* An address: sun_path's bytes, as getsockname() gives them back, and the number of a file's socket (espix_fs_sock()). */
typedef struct {
    uint64_t id;                /* 0 for an abstract name, which its bytes tell */
    uint32_t len;               /* 0 for none */
    char     text[ESPIX_UNIX_PATH];
} espix_unix_name_t;

/* A message on its way, filled in by its sender. */
typedef struct espix_unix_msg espix_unix_msg_t;
espix_unix_msg_t *espix_unix_msg_new(uint32_t len);
uint8_t          *espix_unix_msg_data(espix_unix_msg_t *m);
void              espix_unix_msg_free(espix_unix_msg_t *m);     /* one that was not sent */

/* The type is SOCK_STREAM, SOCK_DGRAM or SOCK_SEQPACKET. NULL when out of memory. */
espix_unix_t *espix_unix_new(int type);
int  espix_unix_pair(int type, espix_unix_t *out[2]);
void espix_unix_close(espix_unix_t *u);

/* A bind in two steps, as a file has to be made between them: 0 from the first is followed by the second, name NULL if it failed. */
int  espix_unix_bind_begin(espix_unix_t *u);
int  espix_unix_bind_end(espix_unix_t *u, const espix_unix_name_t *name);

int  espix_unix_listen(espix_unix_t *u, int backlog);
/* These wait, if they may, until `deadline` in esp_timer's time, -1 for ever: then -EAGAIN, or -EINTR for a signal. */
int  espix_unix_connect(espix_unix_t *u, const espix_unix_name_t *to, bool block, int64_t deadline);     /* NULL: from its peer */
int  espix_unix_accept(espix_unix_t *u, espix_unix_t **out, bool block, int64_t deadline);
int  espix_unix_send(espix_unix_t *u, const espix_unix_name_t *to, espix_unix_msg_t *m, bool block, int64_t deadline);  /* m is gone after 0 */

typedef struct {
    uint32_t want;
    bool     peek, all;         /* MSG_PEEK, MSG_WAITALL */
    int    (*put)(void *ctx, uint32_t at, const void *src, uint32_t n);     /* 0 or -errno */
    void    *ctx;
    /* And what came: */
    uint32_t          whole;    /* the message's length, whatever was wanted of it */
    espix_unix_name_t from;
} espix_unix_rx_t;
int32_t espix_unix_recv(espix_unix_t *u, espix_unix_rx_t *rx, bool block, int64_t deadline);

int     espix_unix_shutdown(espix_unix_t *u, int how);          /* Linux's SHUT_* */
int     espix_unix_type(const espix_unix_t *u);
int     espix_unix_name(espix_unix_t *u, bool peer, espix_unix_name_t *out);     /* -ENOTCONN without a peer */
int32_t espix_unix_unread(espix_unix_t *u);                     /* FIONREAD */
int     espix_unix_error(espix_unix_t *u);                      /* SO_ERROR, which it clears */
bool    espix_unix_listening(espix_unix_t *u);
void    espix_unix_peercred(espix_unix_t *u, struct espix_ucred *out);

/* A poll(): each socket's events are Linux's bits. */
typedef struct espix_unix_wait {
    struct espix_unix_wait *next;
    TaskHandle_t            task;
    int                     fd;     /* a wake descriptor to write, or -1 to notify the task */
    uint8_t                 what;   /* unix.c's: room in the queue, or anything else */
} espix_unix_wait_t;

typedef struct {
    espix_unix_t     *u;
    short             events, revents;
    espix_unix_t     *peer;         /* unix.c's */
    espix_unix_wait_t on_u, on_peer;
} espix_unix_poll_t;

/* Between the two any change wakes the caller, who may do nothing but wait. Both say whether something asked for is there. */
bool espix_unix_poll_begin(espix_unix_poll_t *p, int n, int fd);
bool espix_unix_poll_end(espix_unix_poll_t *p, int n);
