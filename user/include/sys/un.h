/* A Unix socket's address; espix's socket() refuses AF_UNIX. */
#pragma once

#include <sys/socket.h>

struct sockaddr_un {
    sa_family_t sun_family;
    char        sun_path[108];
};
