/* POSIX semaphores, which picolibc lacks (libespix/sync.c, shm.c): in any memory, shared between processes included, or by name. */
#pragma once

#include <fcntl.h>
#include <limits.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SEM_VALUE_MAX INT_MAX
#define SEM_FAILED    ((sem_t *)0)

typedef struct {
    volatile int value;
    volatile int waiters;
} sem_t;

int sem_init(sem_t *s, int pshared, unsigned value);
int sem_destroy(sem_t *s);
sem_t *sem_open(const char *name, int flags, ...);      /* with O_CREAT: mode_t mode, unsigned value */
int sem_close(sem_t *s);
int sem_unlink(const char *name);
int sem_wait(sem_t *s);
int sem_trywait(sem_t *s);
int sem_timedwait(sem_t *s, const struct timespec *abs);
int sem_post(sem_t *s);
int sem_getvalue(sem_t *s, int *value);

#ifdef __cplusplus
}
#endif
