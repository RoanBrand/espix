/* The stdio calls picolibc lacks: printing to a descriptor, and glibc's unlocked line calls. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int vdprintf(int fd, const char *fmt, va_list ap)
{
    char    buf[256];
    va_list aq;
    va_copy(aq, ap);
    const int n = vsnprintf(buf, sizeof(buf), fmt, aq);
    va_end(aq);
    if (n < 0) {
        return n;
    }
    char *p = buf;
    if ((size_t)n >= sizeof(buf)) {
        p = malloc((size_t)n + 1);
        if (p == NULL) {
            errno = ENOMEM;
            return -1;
        }
        vsnprintf(p, (size_t)n + 1, fmt, ap);
    }
    int done = 0;
    while (done < n) {
        const ssize_t w = write(fd, p + done, (size_t)(n - done));
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            done = -1;
            break;
        }
        done += (int)w;
    }
    if (p != buf) {
        free(p);
    }
    return (done < 0) ? -1 : n;
}

int dprintf(int fd, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vdprintf(fd, fmt, ap);
    va_end(ap);
    return n;
}

char  *fgets_unlocked(char *s, int n, FILE *f)                        { return fgets(s, n, f); }
int    fputs_unlocked(const char *s, FILE *f)                         { return fputs(s, f); }
int    fileno_unlocked(FILE *f)                                       { return fileno(f); }
int    fflush_unlocked(FILE *f)                                       { return fflush(f); }
size_t fread_unlocked(void *p, size_t size, size_t n, FILE *f)        { return fread(p, size, n, f); }
size_t fwrite_unlocked(const void *p, size_t size, size_t n, FILE *f) { return fwrite(p, size, n, f); }
