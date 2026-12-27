/* picolibc's <pthread.h>, and what it lacks: robust mutexes, and the protocols, of which only PTHREAD_PRIO_NONE is supported. */
#pragma once

#include_next <pthread.h>
#include <limits.h>     /* PTHREAD_STACK_MIN */

#ifdef __cplusplus
extern "C" {
#endif

#define PTHREAD_MUTEX_STALLED 0
#define PTHREAD_MUTEX_ROBUST  1

#define PTHREAD_PRIO_NONE    0
#define PTHREAD_PRIO_INHERIT 1
#define PTHREAD_PRIO_PROTECT 2

int pthread_mutexattr_setprotocol(pthread_mutexattr_t *a, int protocol);
int pthread_mutexattr_getprotocol(const pthread_mutexattr_t *a, int *protocol);
int pthread_mutexattr_setrobust(pthread_mutexattr_t *a, int robust);
int pthread_mutexattr_getrobust(const pthread_mutexattr_t *a, int *robust);
int pthread_mutex_consistent(pthread_mutex_t *m);

#ifdef __cplusplus
}
#endif
