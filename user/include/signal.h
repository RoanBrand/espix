/* picolibc's <signal.h>, and the thread calls it lacks. */
#pragma once

#include_next <signal.h>
#include <sys/types.h>

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
/* On the S31: without an MMU a signal is its whole process's. */
int pthread_kill(pthread_t t, int sig);

#ifndef NSIG
#define NSIG _NSIG
#endif

/* Linux's real-time signals; libc keeps none for itself. One that is already pending is not queued again. */
#ifndef SIGRTMIN
#define SIGRTMIN 32
#define SIGRTMAX 64
#endif

/* glibc's set operations. */
static inline int sigisemptyset(const sigset_t *s)                          { return *s == 0; }
static inline int sigandset(sigset_t *d, const sigset_t *a, const sigset_t *b) { *d = *a & *b; return 0; }
static inline int sigorset(sigset_t *d, const sigset_t *a, const sigset_t *b)  { *d = *a | *b; return 0; }
