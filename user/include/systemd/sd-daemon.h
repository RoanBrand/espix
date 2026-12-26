/* sd_notify(3): what a Type=notify service tells init (docs/SERVICES.md). In the header, as Linux has it in libsystemd. */
#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Lines such as "READY=1" and "STATUS=...": 1, 0 when nobody asked to be told, or -errno. */
static inline int sd_notify(int unset_environment, const char *state)
{
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    const char *const path = getenv("NOTIFY_SOCKET");
    const size_t len = (path != NULL) ? strlen(path) : 0;
    int r = 0;
    if (len >= sizeof(to.sun_path)) {
        r = -E2BIG;
    } else if (len > 0) {
        memcpy(to.sun_path, path, len);
        if (path[0] == '@') {
            to.sun_path[0] = '\0';
        }
        const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        r = (fd >= 0 && sendto(fd, state, strlen(state), MSG_NOSIGNAL, (struct sockaddr *)&to,
                               offsetof(struct sockaddr_un, sun_path) + len) >= 0) ? 1 : -errno;
        if (fd >= 0) {
            close(fd);
        }
    }
    if (unset_environment) {
        unsetenv("NOTIFY_SOCKET");
    }
    return r;
}
