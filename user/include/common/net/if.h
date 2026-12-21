/* Interface flags, Linux's values, as getifaddrs() reports them. Both builds. */
#pragma once

#define IF_NAMESIZE 16

#ifdef ESPIX_POSIX_APP
#define IFNAMSIZ    IF_NAMESIZE

/* An interface request, Linux's layout, for apps (the kernel has lwIP's); SO_BINDTODEVICE reads ifr_name alone. */
struct ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        short ifr_flags;
        int   ifr_ifindex;
        int   ifr_mtu;
        char  ifr_newname[IFNAMSIZ];
        char  ifr_pad[16];
    };
};
#endif

#define IFF_UP        0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK  0x8
#define IFF_RUNNING   0x40
#define IFF_MULTICAST 0x1000
