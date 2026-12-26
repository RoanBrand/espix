/* A Unix socket's address: a file's path, or a name of its own after a zero byte. */
#pragma once

#include <string.h>
#include <sys/socket.h>

struct sockaddr_un {
    sa_family_t sun_family;
    char        sun_path[108];
};

#define SUN_LEN(s) (sizeof(sa_family_t) + strlen((s)->sun_path))
