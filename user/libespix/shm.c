/* Shared memory and semaphores by name: files in /dev/shm, as Linux's libcs keep them, whose memory a mapping shares. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR_SHM "/dev/shm/"
#define DIR_SEM "/dev/shm/sem."
typedef char path_t[sizeof(DIR_SEM) + NAME_MAX];

static bool path_of(const char *dir, const char *name, path_t path)
{
    name += strspn(name, "/");
    const size_t len = strlen(name);
    if (len == 0 || strchr(name, '/') != NULL || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        errno = EINVAL;
        return false;
    }
    if (len > NAME_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    strcpy(stpcpy(path, dir), name);
    return true;
}

int shm_open(const char *name, int flags, mode_t mode)
{
    path_t path;
    return path_of(DIR_SHM, name, path) ? open(path, flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, mode) : -1;
}

int shm_unlink(const char *name)
{
    path_t path;
    return path_of(DIR_SHM, name, path) ? unlink(path) : -1;
}

/* A semaphore this process has open: the same one for every open of its name. */
struct named {
    struct named *next;
    sem_t        *sem;
    ino_t         ino;
    int           opens;
};
static struct named    *s_named;
static pthread_mutex_t  s_lock;

static sem_t *map_named(int fd)
{
    struct stat st;
    sem_t *sem = SEM_FAILED;
    if (fstat(fd, &st) != 0) {
        return SEM_FAILED;
    }
    pthread_mutex_lock(&s_lock);
    struct named *n = s_named;
    while (n != NULL && n->ino != st.st_ino) {
        n = n->next;
    }
    if (n != NULL) {
        n->opens++;
        sem = n->sem;
    } else if ((n = malloc(sizeof(*n))) != NULL) {
        void *const m = mmap(NULL, sizeof(sem_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) {
            free(n);
        } else {
            sem = m;
            *n  = (struct named){ .next = s_named, .sem = sem, .ino = st.st_ino, .opens = 1 };
            s_named = n;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return sem;
}

/* A new one gets its name once it has its value: whoever opens it by that finds it whole. The descriptor, or -1. */
static int make_named(const char *path, mode_t mode, unsigned value)
{
    static unsigned s_seq;
    const sem_t fresh = { .value = (int)value };
    path_t made;
    if (value > SEM_VALUE_MAX) {
        errno = EINVAL;
        return -1;
    }
    snprintf(made, sizeof(made), "/dev/shm/.sem%d.%u", (int)getpid(), __atomic_fetch_add(&s_seq, 1, __ATOMIC_RELAXED));
    const int fd = open(made, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, mode & 0666);
    if (fd < 0) {
        return -1;
    }
    if (write(fd, &fresh, sizeof(fresh)) != (ssize_t)sizeof(fresh) ||
        renameat2(AT_FDCWD, made, AT_FDCWD, path, RENAME_NOREPLACE) != 0) {
        const int why = errno;
        unlink(made);
        close(fd);
        errno = why;
        return -1;
    }
    return fd;
}

sem_t *sem_open(const char *name, int flags, ...)
{
    path_t   path;
    mode_t   mode  = 0;
    unsigned value = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode  = va_arg(ap, mode_t);
        value = va_arg(ap, unsigned);
        va_end(ap);
    }
    if (!path_of(DIR_SEM, name, path)) {
        return SEM_FAILED;
    }
    int fd = -1;
    do {
        if ((flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL)) {
            fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0 && (errno != ENOENT || !(flags & O_CREAT))) {
                return SEM_FAILED;
            }
        }
        fd = (fd < 0) ? make_named(path, mode, value) : fd;
    } while (fd < 0 && errno == EEXIST && !(flags & O_EXCL));       /* somebody else made it in between */
    if (fd < 0) {
        return SEM_FAILED;
    }
    sem_t *const sem = map_named(fd);
    const int why = errno;
    close(fd);
    errno = why;
    return sem;
}

int sem_close(sem_t *sem)
{
    pthread_mutex_lock(&s_lock);
    struct named **pp = &s_named;
    while (*pp != NULL && (*pp)->sem != sem) {
        pp = &(*pp)->next;
    }
    struct named *const n = *pp;
    const bool last = n != NULL && --n->opens == 0;
    if (last) {
        *pp = n->next;
    }
    pthread_mutex_unlock(&s_lock);
    if (n == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (last) {
        free(n);
        munmap(sem, sizeof(*sem));
    }
    return 0;
}

int sem_unlink(const char *name)
{
    path_t path;
    return path_of(DIR_SEM, name, path) ? unlink(path) : -1;
}
