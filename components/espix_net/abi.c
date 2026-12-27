/*
 * The network's answers to the syscall layer: gethostname() for the kernel. An
 * app's sockets are its syscalls; lwIP's names are libespix's (user/libespix/lwip.c).
 */

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "espix_kernel.h"
#include "espix_net.h"

/*
 * gethostname(), from the one source of truth.
 *
 * The name is /etc/hostname, applied to every netif at boot and changed by
 * `hostname`. A program that asks -- Mosquitto does, for the default $SYS
 * topic root -- should see what the shell's `hostname` prints, not a second
 * copy of it.
 *
 * A real global symbol: libsmb2 calls gethostname() from the kernel, inside
 * smb2_serve_port(), and an app's GETHOSTNAME syscall reaches it too.
 *
 * POSIX: truncate and NUL-terminate, and report ENAMETOOLONG if it did not fit.
 */
int gethostname(char *name, size_t len)
{
    if (name == NULL || len == 0) {
        errno = EINVAL;
        return -1;
    }

    const char *host = espix_net_hostname();
    if (host == NULL) {
        host = "";
    }

    const size_t n = strlen(host);
    if (n >= len) {
        memcpy(name, host, len - 1);
        name[len - 1] = '\0';
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(name, host, n + 1);
    return 0;
}
