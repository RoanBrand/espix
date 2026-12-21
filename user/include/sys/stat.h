/* picolibc's <sys/stat.h>, plus the utimensat() markers it keeps for Cygwin and RTEMS, at Linux's values. */
#pragma once

#include_next <sys/stat.h>

#ifndef UTIME_NOW
#define UTIME_NOW  ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)
#endif

#ifdef __cplusplus
extern "C" {
#endif

int futimens(int fd, const struct timespec times[2]);

#ifdef __cplusplus
}
#endif
