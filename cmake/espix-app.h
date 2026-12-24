/*
 * Force-included into every IDF-project app (cmake/espix-app.cmake): where IDF's headers have IDF's
 * values and the kernel takes Linux's, espix's own in their place, and names IDF's do not declare.
 * Sockets stay lwIP's, whose names libespix answers (user/libespix/lwip.c).
 */
#pragma once

/* IDF's sys/poll.h and sys/termios.h are then empty: poll's names are here (and need no libc header, which would
 * be too early for offt64.h), and termios' in <termios.h>. */
#define _ESP_PLATFORM_SYS_POLL_H_
#define __ESP_SYS_TERMIOS_H__
#include <poll.h>

const char *gai_strerror(int err);

/* A terminal's requests on fds 0-2, which espix's tty answers; IDF's sys/ioctl.h has none. */
#ifndef TIOCGWINSZ
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#endif
#ifndef _ESPIX_WINSIZE_DEFINED
#define _ESPIX_WINSIZE_DEFINED
struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};
#endif
