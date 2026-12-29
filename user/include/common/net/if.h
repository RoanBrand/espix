/* Interface flags, Linux's values, as getifaddrs() reports them. Both builds. */
#pragma once

#define IF_NAMESIZE 16

#ifdef ESPIX_POSIX_APP
#define IFNAMSIZ    IF_NAMESIZE

#include <sys/socket.h>

/* An interface request, Linux's layout, for apps (the kernel has lwIP's); SO_BINDTODEVICE reads ifr_name alone. */
struct ifmap {
    unsigned long  mem_start, mem_end;
    unsigned short base_addr;
    unsigned char  irq, dma, port;
};

struct ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        struct sockaddr ifr_addr, ifr_dstaddr, ifr_broadaddr, ifr_netmask, ifr_hwaddr;
        short           ifr_flags;
        int             ifr_ifindex, ifr_metric, ifr_mtu, ifr_qlen;
        struct ifmap    ifr_map;
        char            ifr_newname[IFNAMSIZ];
    };
};

struct ifconf {
    int ifc_len;
    union {
        char         *ifc_buf;
        struct ifreq *ifc_req;
    };
};

struct if_nameindex {
    unsigned int if_index;
    char        *if_name;
};

#ifdef __cplusplus
extern "C" {
#endif

unsigned int         if_nametoindex(const char *name);
char                *if_indextoname(unsigned int index, char *name);
struct if_nameindex *if_nameindex(void);
void                 if_freenameindex(struct if_nameindex *list);

#ifdef __cplusplus
}
#endif
#endif

#define IFF_UP        0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK  0x8
#define IFF_POINTOPOINT 0x10
#define IFF_RUNNING   0x40
#define IFF_NOARP     0x80
#define IFF_MULTICAST 0x1000
