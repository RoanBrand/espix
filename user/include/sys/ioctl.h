/* ioctl(): FIONBIO, FIONREAD and an interface's on a socket, and a terminal's on fds 0-2, FIONREAD there too. Linux's numbers. */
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

/* Of an interface: struct ifreq, or struct ifconf (net/if.h). */
#define SIOCGIFNAME    0x8910
#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCGIFADDR    0x8915
#define SIOCGIFDSTADDR 0x8917
#define SIOCGIFBRDADDR 0x8919
#define SIOCGIFNETMASK 0x891B
#define SIOCGIFMETRIC  0x891D
#define SIOCGIFMTU     0x8921
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942
#define SIOCGIFMAP     0x8970
/* Root's, of an interface a program is (linux/if_tun.h). */
#define SIOCSIFFLAGS   0x8914
#define SIOCSIFADDR    0x8916
#define SIOCSIFDSTADDR 0x8918
#define SIOCSIFBRDADDR 0x891A
#define SIOCSIFNETMASK 0x891C
#define SIOCSIFMETRIC  0x891E
#define SIOCSIFMTU     0x8922
#define SIOCSIFHWADDR  0x8924
#define SIOCSIFTXQLEN  0x8943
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
