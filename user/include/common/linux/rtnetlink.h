/* The interfaces, addresses, routes and neighbours as netlink messages, Linux's layout. Both builds. */
#pragma once

#include <linux/netlink.h>

#define RTM_NEWLINK  16
#define RTM_DELLINK  17
#define RTM_GETLINK  18
#define RTM_NEWADDR  20
#define RTM_DELADDR  21
#define RTM_GETADDR  22
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26
#define RTM_NEWNEIGH 28
#define RTM_DELNEIGH 29
#define RTM_GETNEIGH 30

struct rtgenmsg {
    unsigned char rtgen_family;
};

struct rtattr {
    unsigned short rta_len, rta_type;
};

#define RTA_ALIGN(len)     (((len) + 3U) & ~3U)
#define RTA_LENGTH(len)    (RTA_ALIGN(sizeof(struct rtattr)) + (len))
#define RTA_SPACE(len)     RTA_ALIGN(RTA_LENGTH(len))
#define RTA_DATA(rta)      ((void *)((char *)(rta) + RTA_LENGTH(0)))
#define RTA_PAYLOAD(rta)   ((int)((rta)->rta_len) - (int)RTA_LENGTH(0))
#define RTA_OK(rta, len)   ((len) >= (int)sizeof(struct rtattr) && (rta)->rta_len >= sizeof(struct rtattr) && (rta)->rta_len <= (len))
#define RTA_NEXT(rta, len) ((len) -= RTA_ALIGN((rta)->rta_len), (struct rtattr *)((char *)(rta) + RTA_ALIGN((rta)->rta_len)))

struct ifinfomsg {
    unsigned char  ifi_family, __ifi_pad;
    unsigned short ifi_type;
    int            ifi_index;
    unsigned       ifi_flags, ifi_change;
};
enum { IFLA_ADDRESS = 1, IFLA_BROADCAST, IFLA_IFNAME, IFLA_MTU, IFLA_LINK, IFLA_QDISC, IFLA_STATS, IFLA_OPERSTATE = 16 };
#define IFLA_RTA(r)     ((struct rtattr *)((char *)(r) + NLMSG_ALIGN(sizeof(struct ifinfomsg))))
#define IFLA_PAYLOAD(n) NLMSG_PAYLOAD(n, sizeof(struct ifinfomsg))

struct rtnl_link_stats {
    uint32_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_errors, tx_errors, rx_dropped, tx_dropped;
    uint32_t multicast, collisions;
    uint32_t rx_length_errors, rx_over_errors, rx_crc_errors, rx_frame_errors, rx_fifo_errors, rx_missed_errors;
    uint32_t tx_aborted_errors, tx_carrier_errors, tx_fifo_errors, tx_heartbeat_errors, tx_window_errors;
    uint32_t rx_compressed, tx_compressed, rx_nohandler;
};

struct ifaddrmsg {
    uint8_t  ifa_family, ifa_prefixlen, ifa_flags, ifa_scope;
    uint32_t ifa_index;
};
enum { IFA_ADDRESS = 1, IFA_LOCAL, IFA_LABEL, IFA_BROADCAST };
#define IFA_F_TENTATIVE 0x40
#define IFA_F_PERMANENT 0x80
#define IFA_RTA(r)      ((struct rtattr *)((char *)(r) + NLMSG_ALIGN(sizeof(struct ifaddrmsg))))
#define IFA_PAYLOAD(n)  NLMSG_PAYLOAD(n, sizeof(struct ifaddrmsg))

struct rtmsg {
    unsigned char rtm_family, rtm_dst_len, rtm_src_len, rtm_tos, rtm_table, rtm_protocol, rtm_scope, rtm_type;
    unsigned      rtm_flags;
};
enum { RTA_DST = 1, RTA_SRC, RTA_IIF, RTA_OIF, RTA_GATEWAY, RTA_PRIORITY, RTA_PREFSRC };
#define RT_TABLE_MAIN     254
#define RTN_UNICAST       1
#define RTPROT_KERNEL     2
#define RTPROT_DHCP       16
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK     253
#define RT_SCOPE_HOST     254
#define RTM_RTA(r)        ((struct rtattr *)((char *)(r) + NLMSG_ALIGN(sizeof(struct rtmsg))))
#define RTM_PAYLOAD(n)    NLMSG_PAYLOAD(n, sizeof(struct rtmsg))

struct ndmsg {
    uint8_t  ndm_family, ndm_pad1;
    uint16_t ndm_pad2;
    int32_t  ndm_ifindex;
    uint16_t ndm_state;
    uint8_t  ndm_flags, ndm_type;
};
enum { NDA_DST = 1, NDA_LLADDR };
#define NUD_REACHABLE 0x02
#define NDA_RTA(r)    ((struct rtattr *)((char *)(r) + NLMSG_ALIGN(sizeof(struct ndmsg))))
