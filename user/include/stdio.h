/* picolibc's <stdio.h>, and the POSIX pipes to a command it lacks. */
#pragma once

#include_next <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

FILE *popen(const char *command, const char *mode);
int   pclose(FILE *stream);
int   dprintf(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int   vdprintf(int fd, const char *fmt, __gnuc_va_list ap);

/* glibc's unlocked line calls: espix's stdio takes the lock, so these are the locked ones. */
char  *fgets_unlocked(char *s, int n, FILE *f);
int    fputs_unlocked(const char *s, FILE *f);
int    fileno_unlocked(FILE *f);
int    fflush_unlocked(FILE *f);
size_t fread_unlocked(void *p, size_t size, size_t n, FILE *f);
size_t fwrite_unlocked(const void *p, size_t size, size_t n, FILE *f);

#ifdef __cplusplus
}
#endif
