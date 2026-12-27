/* Netlink messages, Linux's layout. Both builds. */
#pragma once

#include <stdint.h>

#define NETLINK_ROUTE 0

struct sockaddr_nl {
    uint16_t nl_family;         /* AF_NETLINK */
    uint16_t nl_pad;
    uint32_t nl_pid;            /* 0 for the kernel */
    uint32_t nl_groups;
};

struct nlmsghdr {
    uint32_t nlmsg_len;         /* with this header */
    uint16_t nlmsg_type, nlmsg_flags;
    uint32_t nlmsg_seq, nlmsg_pid;
};

#define NLM_F_REQUEST 0x001
#define NLM_F_MULTI   0x002
#define NLM_F_ACK     0x004
#define NLM_F_ROOT    0x100
#define NLM_F_MATCH   0x200
#define NLM_F_DUMP    (NLM_F_ROOT | NLM_F_MATCH)

#define NLMSG_ALIGNTO     4U
#define NLMSG_ALIGN(len)  (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN      ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define NLMSG_SPACE(len)  NLMSG_ALIGN(NLMSG_LENGTH(len))
#define NLMSG_DATA(h)     ((void *)((char *)(h) + NLMSG_HDRLEN))
#define NLMSG_OK(h, len)  ((len) >= (int)sizeof(struct nlmsghdr) && (h)->nlmsg_len >= sizeof(struct nlmsghdr) && \
                           (h)->nlmsg_len <= (uint32_t)(len))
#define NLMSG_NEXT(h, len) ((len) -= NLMSG_ALIGN((h)->nlmsg_len), (struct nlmsghdr *)((char *)(h) + NLMSG_ALIGN((h)->nlmsg_len)))
#define NLMSG_PAYLOAD(h, len) ((h)->nlmsg_len - NLMSG_SPACE(len))

#define NLMSG_NOOP     1
#define NLMSG_ERROR    2
#define NLMSG_DONE     3
#define NLMSG_MIN_TYPE 16

struct nlmsgerr {
    int             error;      /* -errno, or 0 for an acknowledgement */
    struct nlmsghdr msg;
};
