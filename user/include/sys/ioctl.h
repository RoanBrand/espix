/* ioctl(): FIONBIO and FIONREAD on a socket, and a terminal's on fds 0-2, FIONREAD there too. Linux's numbers. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TCSBRK     0x5409
#define TCXONC     0x540A
#define TCFLSH     0x540B
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define SIOCATMARK 0x8905
#define FIONREAD   0x541B
#define FIONBIO    0x5421

struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

int ioctl(int fd, unsigned long req, ...);

#ifdef __cplusplus
}
#endif
