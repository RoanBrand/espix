/* A Unix socket's address, in lwIP's sockaddr layout; espix's socket() refuses AF_UNIX. */
#pragma once

#include <sys/socket.h>

struct sockaddr_un {
    uint8_t     sun_len;
    sa_family_t sun_family;
    char        sun_path[108];
};
