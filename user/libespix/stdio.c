/* The stdio calls picolibc lacks: printing to a descriptor, a stream into memory, and glibc's unlocked line calls. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

typedef struct {
    char  **ptr;
    size_t *size;
    char   *buf;
    size_t  len, room, at;
} memstream_t;

static ssize_t memstream_write(void *cookie, const void *data, size_t n)
{
    memstream_t *const m = cookie;
    if (m->at + n >= m->room) {
        const size_t room = (m->at + n + 1) * 2;
        char *const  more = realloc(m->buf, room);
        if (more == NULL) {
            errno = ENOMEM;
            return -1;
        }
        memset(more + m->room, 0, room - m->room);      /* a seek may have left a gap */
        m->buf  = more;
        m->room = room;
    }
    memcpy(m->buf + m->at, data, n);
    m->at += n;
    m->len = (m->at > m->len) ? m->at : m->len;
    *m->ptr  = m->buf;
    *m->size = m->at;
    return (ssize_t)n;
}

static __off_t memstream_seek(void *cookie, __off_t off, int whence)
{
    memstream_t *const m    = cookie;
    const __off_t      from = (whence == SEEK_CUR) ? (__off_t)m->at : (whence == SEEK_END) ? (__off_t)m->len : 0;
    if (off < -from) {
        errno = EINVAL;
        return -1;
    }
    m->at    = (size_t)(from + off);
    *m->size = (m->at < m->len) ? m->at : m->len;
    return (__off_t)m->at;
}

static int memstream_close(void *cookie)
{
    free(cookie);
    return 0;
}

FILE *open_memstream(char **ptr, size_t *size)
{
    memstream_t *const m = calloc(1, sizeof(*m));
    if (m == NULL || (m->buf = calloc(1, m->room = 64)) == NULL) {
        free(m);
        return NULL;
    }
    m->ptr  = ptr;
    m->size = size;
    FILE *const f = funopen(m, NULL, memstream_write, memstream_seek, memstream_close);
    if (f == NULL) {
        free(m->buf);
        free(m);
        return NULL;
    }
    *ptr  = m->buf;
    *size = 0;
    return f;
}

char  *fgets_unlocked(char *s, int n, FILE *f)                        { return fgets(s, n, f); }
int    fputs_unlocked(const char *s, FILE *f)                         { return fputs(s, f); }
int    fileno_unlocked(FILE *f)                                       { return fileno(f); }
int    fflush_unlocked(FILE *f)                                       { return fflush(f); }
size_t fread_unlocked(void *p, size_t size, size_t n, FILE *f)        { return fread(p, size, n, f); }
size_t fwrite_unlocked(const void *p, size_t size, size_t n, FILE *f) { return fwrite(p, size, n, f); }
