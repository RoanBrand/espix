/* An interface's own address, as getifaddrs() reports it; there are no packet sockets. */
#pragma once

#include <sys/socket.h>

struct sockaddr_ll {
    unsigned short sll_family;      /* AF_PACKET */
    unsigned short sll_protocol;
    int            sll_ifindex;
    unsigned short sll_hatype;      /* 1 Ethernet, 772 loopback */
    unsigned char  sll_pkttype, sll_halen;
    unsigned char  sll_addr[8];
};
