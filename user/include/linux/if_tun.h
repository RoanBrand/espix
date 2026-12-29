/* A program as a network interface: open("/dev/net/tun"), then TUNSETIFF. One packet a read() and a write(). Linux's numbers. */
#pragma once

#include <sys/ioctl.h>

#define TUNSETIFF       0x400454CA      /* struct ifreq: IFF_TUN | IFF_NO_PI, and a name, "" or with a %d to have one chosen */
#define TUNGETFEATURES  0x800454CF      /* unsigned int */
#define TUNGETIFF       0x800454D2

#define IFF_TUN         0x0001
#define IFF_TAP         0x0002          /* not here: packets, no Ethernet */
#define IFF_NO_PI       0x1000          /* no header before a packet: always here */
