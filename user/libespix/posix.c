/* syslog() to /dev/log, and dlopen(), which fails: no loader runs inside an app. */
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

#include "sys.h"

static const char *s_ident;
static int         s_opt, s_facility = LOG_USER;
static int         s_mask = LOG_UPTO(LOG_DEBUG);

void openlog(const char *ident, int option, int facility)
{
    s_ident    = ident;
    s_opt      = option;
    s_facility = (facility != 0) ? facility : s_facility;
}

void closelog(void)
{
    s_ident = NULL;
    s_opt   = 0;
}

int setlogmask(int mask)
{
    const int old = s_mask;
    if (mask != 0) {
        s_mask = mask;
    }
    return old;
}

void vsyslog(int priority, const char *format, va_list ap)
{
    static const struct sockaddr_un to = { .sun_family = AF_UNIX, .sun_path = "/dev/log" };
    if (!(s_mask & LOG_MASK(LOG_PRI(priority)))) {
        return;
    }
    const int was = errno;
    char msg[1024], pid[16] = "";
    if (s_opt & LOG_PID) {
        snprintf(pid, sizeof(pid), "[%d]", (int)getpid());
    }
    int at = snprintf(msg, sizeof(msg), "<%d>", (priority & LOG_FACMASK) ? priority : priority | s_facility);
    const int text = at;
    if (s_ident != NULL || pid[0] != '\0') {
        at += snprintf(msg + at, 64, "%.40s%s: ", (s_ident != NULL) ? s_ident : "", pid);
    }
    errno = was;                /* for %m */
    at += vsnprintf(msg + at, sizeof(msg) - (size_t)at, format, ap);
    at = (at < (int)sizeof(msg)) ? at : (int)sizeof(msg) - 1;

    if (s_opt & LOG_PERROR) {
        fprintf(stderr, "%s\n", msg + text);
    }
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        (void)sendto(fd, msg, (size_t)at, 0, (const struct sockaddr *)&to, sizeof(to));
        close(fd);
    }
    errno = was;
}

void syslog(int priority, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    vsyslog(priority, format, ap);
    va_end(ap);
}

void *dlopen(const char *filename, int flags)
{
    (void)filename;
    (void)flags;
    return NULL;
}

void *dlsym(void *handle, const char *symbol)
{
    (void)handle;
    (void)symbol;
    return NULL;
}

int dlclose(void *handle)
{
    (void)handle;
    return -1;
}

char *dlerror(void)
{
    return (char *)"Dynamic loading not supported";
}
