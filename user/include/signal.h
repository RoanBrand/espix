/* picolibc's <signal.h>, and the thread call it lacks. */
#pragma once

#include_next <signal.h>

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old);

#ifndef NSIG
#define NSIG _NSIG
#endif

/* glibc's set operations. */
static inline int sigisemptyset(const sigset_t *s)                          { return *s == 0; }
static inline int sigandset(sigset_t *d, const sigset_t *a, const sigset_t *b) { *d = *a & *b; return 0; }
static inline int sigorset(sigset_t *d, const sigset_t *a, const sigset_t *b)  { *d = *a | *b; return 0; }
