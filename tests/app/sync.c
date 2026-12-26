/*
 * Locks between threads, and between processes in memory they share: testapp sync. Nothing here is espix's, so Linux can
 * be asked what the answers are:
 *
 *   cc -pthread -DSYNC_MAIN -o sync tests/app/sync.c && ./sync
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

#include "peer.h"

#define FILE_SHARED "/dev/shm/espix-sync"
#define TURNS 5000

/* What the two processes share. */
struct all {
    pthread_mutex_t    mutex, recursive, checked, robust;
    pthread_cond_t     cond, mono;
    pthread_rwlock_t   rw;
    pthread_barrier_t  barrier;
    pthread_spinlock_t spin;
    sem_t              sem, one;
    volatile int       count, flag, asleep;
};
static struct all *s_all;

#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

static struct timespec in_ms(clockid_t clk, long ms)
{
    struct timespec t;
    clock_gettime(clk, &t);
    t.tv_nsec += ms % 1000 * 1000000;
    t.tv_sec  += ms / 1000 + t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    return t;
}

static long ms_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void nap(int ms) { usleep((useconds_t)ms * 1000); }

static struct all *map_all(int fd)
{
    void *const m = mmap(NULL, sizeof(struct all), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return (m != MAP_FAILED) ? m : NULL;
}

static bool make_all(struct all *a)
{
    pthread_mutexattr_t m;
    pthread_condattr_t c;
    pthread_rwlockattr_t r;
    pthread_barrierattr_t b;
    int v = -1, w = -1;
    pthread_mutexattr_init(&m);
    pthread_condattr_init(&c);
    pthread_rwlockattr_init(&r);
    pthread_barrierattr_init(&b);
    bool ok = pthread_mutexattr_getpshared(&m, &v) == 0 && v == PTHREAD_PROCESS_PRIVATE && pthread_mutexattr_getrobust(&m, &w) == 0 && w == PTHREAD_MUTEX_STALLED
           && pthread_mutexattr_setpshared(&m, PTHREAD_PROCESS_SHARED) == 0 && pthread_condattr_setpshared(&c, PTHREAD_PROCESS_SHARED) == 0
           && pthread_rwlockattr_setpshared(&r, PTHREAD_PROCESS_SHARED) == 0 && pthread_barrierattr_setpshared(&b, PTHREAD_PROCESS_SHARED) == 0
           && pthread_mutexattr_getpshared(&m, &v) == 0 && v == PTHREAD_PROCESS_SHARED && pthread_mutexattr_setpshared(&m, 7) == EINVAL
           && pthread_mutexattr_gettype(&m, &v) == 0;
    ok = ok && pthread_mutex_init(&a->mutex, &m) == 0;
    ok = ok && pthread_mutexattr_settype(&m, PTHREAD_MUTEX_RECURSIVE) == 0 && pthread_mutex_init(&a->recursive, &m) == 0;
    ok = ok && pthread_mutexattr_settype(&m, PTHREAD_MUTEX_ERRORCHECK) == 0 && pthread_mutex_init(&a->checked, &m) == 0;
    ok = ok && pthread_mutexattr_settype(&m, PTHREAD_MUTEX_NORMAL) == 0 && pthread_mutexattr_setrobust(&m, PTHREAD_MUTEX_ROBUST) == 0
            && pthread_mutex_init(&a->robust, &m) == 0;
    ok = ok && pthread_cond_init(&a->cond, &c) == 0 && pthread_condattr_setclock(&c, CLOCK_MONOTONIC) == 0 && pthread_cond_init(&a->mono, &c) == 0;
    ok = ok && pthread_rwlock_init(&a->rw, &r) == 0 && pthread_barrier_init(&a->barrier, &b, 2) == 0 && pthread_barrier_init(&a->barrier, &b, 0) == EINVAL
            && pthread_barrier_init(&a->barrier, &b, 2) == 0;
    ok = ok && pthread_spin_init(&a->spin, PTHREAD_PROCESS_SHARED) == 0 && sem_init(&a->sem, 1, 0) == 0 && sem_init(&a->one, 1, 1) == 0;
    a->count = a->flag = a->asleep = 0;
    return ok;
}

/* One added under a lock, n times over: which lock, by its letter. */
static void add(struct all *a, char lock, int n)
{
    for (int i = 0; i < n; i++) {
        switch (lock) {
        case 'm': pthread_mutex_lock(&a->mutex); break;
        case 'R': (void)pthread_mutex_lock(&a->robust); break;
        case 'p': pthread_spin_lock(&a->spin); break;
        case 's': while (sem_wait(&a->one) != 0) {} break;
        case 'w': pthread_rwlock_wrlock(&a->rw); break;
        }
        a->count = a->count + 1;
        switch (lock) {
        case 'm': pthread_mutex_unlock(&a->mutex); break;
        case 'R': pthread_mutex_unlock(&a->robust); break;
        case 'p': pthread_spin_unlock(&a->spin); break;
        case 's': sem_post(&a->one); break;
        case 'w': pthread_rwlock_unlock(&a->rw); break;
        }
    }
}

/* Wait on the condition until the flag is up: 0, or why not. */
static int await_flag(struct all *a, pthread_cond_t *c, const struct timespec *abs)
{
    int r = 0;
    pthread_mutex_lock(&a->mutex);
    a->asleep++;
    while (a->flag == 0 && r == 0) {
        r = (abs != NULL) ? pthread_cond_timedwait(c, &a->mutex, abs) : pthread_cond_wait(c, &a->mutex);
    }
    a->asleep--;
    pthread_mutex_unlock(&a->mutex);
    return r;
}

static void sleepers(struct all *a, int n)
{
    for (int seen = -1; seen != n; nap(5)) {
        pthread_mutex_lock(&a->mutex);
        seen = a->asleep;
        pthread_mutex_unlock(&a->mutex);
    }
    nap(20);
}

static void raise_flag(struct all *a, pthread_cond_t *c, bool all)
{
    pthread_mutex_lock(&a->mutex);
    a->flag = 1;
    pthread_mutex_unlock(&a->mutex);
    (void)(all ? pthread_cond_broadcast(c) : pthread_cond_signal(c));
}

/* ------------------------------------------------------------------ threads */

struct job {
    pthread_t   t;
    struct all *a;
    char        what;
    int         n, r;
};

static void *run(void *arg)
{
    struct job *const j = arg;
    struct all *const a = j->a;
    struct timespec t;
    switch (j->what) {
    case 'T': j->r = pthread_mutex_trylock(&a->recursive); break;
    case 'E': j->r = pthread_mutex_unlock(&a->checked); break;
    case 'L': t = in_ms(CLOCK_REALTIME, 60); j->r = pthread_mutex_timedlock(&a->mutex, &t); break;
    case 'c': j->r = await_flag(a, &a->cond, NULL); break;
    case 'd': j->r = pthread_rwlock_tryrdlock(&a->rw); break;
    case 'D': j->r = pthread_rwlock_trywrlock(&a->rw); break;
    case 'W': t = in_ms(CLOCK_REALTIME, 60); j->r = pthread_rwlock_timedwrlock(&a->rw, &t); break;
    case 'u': j->r = pthread_rwlock_unlock(&a->rw); break;
    case 'b':
        for (int i = 0; i < j->n; i++) {
            j->r += pthread_barrier_wait(&a->barrier) == PTHREAD_BARRIER_SERIAL_THREAD;
        }
        break;
    case 'x': j->r = pthread_mutex_lock(&a->robust); break;       /* and it ends with it */
    case 'k': nap(j->n); j->r = kill(s_peer.pid, SIGKILL); break;
    default:  add(a, j->what, j->n); break;
    }
    return NULL;
}

static int one(struct all *a, char what)
{
    struct job j = { .a = a, .what = what };
    pthread_create(&j.t, NULL, run, &j);
    pthread_join(j.t, NULL);
    return j.r;
}

/* Four threads at it at once; what each answered, added up. */
static int four(struct all *a, char what, int n)
{
    struct job j[4];
    int sum = 0;
    for (int i = 0; i < 4; i++) {
        j[i] = (struct job){ .a = a, .what = what, .n = n };
        pthread_create(&j[i].t, NULL, run, &j[i]);
    }
    if (what == 'c') {
        sleepers(a, 4);
        raise_flag(a, &a->cond, true);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(j[i].t, NULL);
        sum += j[i].r;
    }
    return sum;
}

static bool counts(struct all *a, char lock)
{
    a->count = 0;
    (void)four(a, lock, TURNS);
    return a->count == 4 * TURNS;
}

static jmp_buf s_out;
static int     s_rang;

static void ring(int sig) { (void)sig; s_rang++; }
static void jump(int sig) { (void)sig; longjmp(s_out, 1); }

static void ring_in(int ms, void (*handler)(int))
{
    const struct sigaction sa = { .sa_handler = handler };
    const struct itimerval t = { .it_value.tv_usec = ms * 1000 };
    sigaction(SIGALRM, &sa, NULL);
    setitimer(ITIMER_REAL, &t, NULL);
}

/* A signal during a wait: its handler runs, and may not come back. */
static void signals(struct all *a)
{
    sigset_t alrm;
    ring_in(50, ring);
    check("a signal ends a semaphore's wait", FAILS(EINTR, sem_wait(&a->sem)) && s_rang == 1);
    struct timespec abs = in_ms(CLOCK_REALTIME, 150);
    pthread_mutex_lock(&a->mutex);
    ring_in(50, ring);
    check("and not a mutex's", pthread_mutex_timedlock(&a->mutex, &abs) == ETIMEDOUT && s_rang == 2);
    pthread_mutex_unlock(&a->mutex);
    if (setjmp(s_out) == 0) {
        ring_in(50, jump);
        sem_wait(&a->sem);
    }
    signal(SIGALRM, SIG_DFL);
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    pthread_sigmask(SIG_UNBLOCK, &alrm, NULL);
    check("a handler may leave one for good", counts(a, 's') && sem_post(&a->sem) == 0 && sem_wait(&a->sem) == 0);
}

static void threads(void)
{
    static struct all a;
    static pthread_mutex_t fixed = PTHREAD_MUTEX_INITIALIZER, zero;
    static pthread_cond_t  never = PTHREAD_COND_INITIALIZER;
    memset(&a, 0, sizeof(a));
    check("attributes, and a lock of each kind", make_all(&a));
    check("a static mutex", pthread_mutex_trylock(&fixed) == 0 && pthread_mutex_trylock(&fixed) == EBUSY && pthread_mutex_unlock(&fixed) == 0 && pthread_mutex_lock(&fixed) == 0);
    check("one of zeros", pthread_mutex_lock(&zero) == 0 && pthread_mutex_trylock(&zero) == EBUSY && pthread_mutex_unlock(&zero) == 0 && pthread_mutex_destroy(&zero) == 0);

    bool ok = true;
    for (int i = 0; i < 100; i++) {
        ok = ok && pthread_mutex_lock(&a.recursive) == 0;
    }
    for (int i = 0; i < 99; i++) {
        ok = ok && pthread_mutex_unlock(&a.recursive) == 0;
    }
    check("a recursive one is held until its last unlock", ok && one(&a, 'T') == EBUSY && pthread_mutex_trylock(&a.recursive) == 0 && pthread_mutex_unlock(&a.recursive) == 0
              && pthread_mutex_unlock(&a.recursive) == 0 && pthread_mutex_unlock(&a.recursive) == EPERM);
    check("an error-checking one", pthread_mutex_unlock(&a.checked) == EPERM && pthread_mutex_lock(&a.checked) == 0 && pthread_mutex_lock(&a.checked) == EDEADLK
              && pthread_mutex_trylock(&a.checked) == EBUSY && one(&a, 'E') == EPERM && pthread_mutex_unlock(&a.checked) == 0);

    pthread_mutex_lock(&a.mutex);
    long t = ms_now();
    check("a timed lock gives up", one(&a, 'L') == ETIMEDOUT && ms_now() - t >= 55);
    pthread_mutex_unlock(&a.mutex);
    struct timespec bad = { .tv_nsec = 1000000000 };
    check("a time that is none matters only to a wait", pthread_mutex_timedlock(&a.mutex, &bad) == 0 && pthread_mutex_timedlock(&a.mutex, &bad) == EINVAL
              && pthread_mutex_unlock(&a.mutex) == 0);

    check("four threads count under a mutex", counts(&a, 'm'));
    check("under a robust one", counts(&a, 'R'));
    check("under a spinlock", counts(&a, 'p'));
    check("under a semaphore", counts(&a, 's'));
    check("under a write lock", counts(&a, 'w'));

    a.flag = 0;
    check("a broadcast wakes all four", four(&a, 'c', 0) == 0);
    a.flag = 0;
    struct timespec abs = in_ms(CLOCK_REALTIME, 60);
    t = ms_now();
    check("a timed wait gives up, with the mutex", await_flag(&a, &a.cond, &abs) == ETIMEDOUT && ms_now() - t >= 55);
    abs = in_ms(CLOCK_MONOTONIC, 60);
    t   = ms_now();
    check("and by the monotonic clock", await_flag(&a, &a.mono, &abs) == ETIMEDOUT && ms_now() - t >= 55 && ms_now() - t < 1000);
    check("a signal nobody waits for is nothing", pthread_cond_signal(&never) == 0 && pthread_cond_broadcast(&never) == 0);

    check("two readers, no writer", pthread_rwlock_rdlock(&a.rw) == 0 && one(&a, 'd') == 0 && one(&a, 'D') == EBUSY && one(&a, 'W') == ETIMEDOUT);
    check("a writer once both have left", pthread_rwlock_unlock(&a.rw) == 0 && one(&a, 'D') == EBUSY && one(&a, 'u') == 0 && pthread_rwlock_wrlock(&a.rw) == 0);
    check("and nobody beside it", one(&a, 'd') == EBUSY && one(&a, 'D') == EBUSY && pthread_rwlock_unlock(&a.rw) == 0 && one(&a, 'd') == 0 && one(&a, 'u') == 0);

    pthread_barrier_init(&a.barrier, NULL, 4);
    check("a barrier, thirty times over, has one of the four stand out each time", four(&a, 'b', 30) == 30);

    signals(&a);
    int v = -1;
    abs = in_ms(CLOCK_REALTIME, 60);
    check("a semaphore", FAILS(EAGAIN, sem_trywait(&a.sem)) && sem_post(&a.sem) == 0 && sem_post(&a.sem) == 0 && sem_getvalue(&a.sem, &v) == 0 && v == 2
              && sem_wait(&a.sem) == 0 && sem_trywait(&a.sem) == 0 && FAILS(ETIMEDOUT, sem_timedwait(&a.sem, &abs)));
    check("which has a most", sem_init(&a.sem, 0, SEM_VALUE_MAX) == 0 && FAILS(EOVERFLOW, sem_post(&a.sem)) && FAILS(EINVAL, sem_init(&a.sem, 0, (unsigned)SEM_VALUE_MAX + 1)));

    check("a thread that ends with a robust mutex leaves it", one(&a, 'x') == 0 && pthread_mutex_lock(&a.robust) == EOWNERDEAD);
    check("made consistent, it is as before", pthread_mutex_consistent(&a.robust) == 0 && pthread_mutex_consistent(&a.robust) == EINVAL && pthread_mutex_unlock(&a.robust) == 0
              && pthread_mutex_lock(&a.robust) == 0 && pthread_mutex_unlock(&a.robust) == 0 && pthread_mutex_unlock(&a.robust) == EPERM);
}

/* ------------------------------------------------------------------ processes */

/* What the other process is told, a letter each; X ends it with a thread asleep on the mutex. */
int sync_peer(const char *file)
{
    char line[80];
    struct all *const a = map_all(open(file, O_RDWR));
    sem_t *named = SEM_FAILED;
    while (a != NULL && fgets(line, sizeof(line), stdin) != NULL && line[0] != 'q') {
        int r = 0;
        switch (line[0]) {
        case 'l': r = pthread_mutex_lock(&a->mutex); break;
        case 't': r = pthread_mutex_trylock(&a->mutex); break;
        case 'u': r = pthread_mutex_unlock(&a->mutex); break;
        case 'e': r = pthread_mutex_unlock(&a->checked); break;
        case 'a': add(a, line[1], TURNS); break;
        case 'c': r = await_flag(a, &a->cond, NULL); break;
        case 'C': raise_flag(a, &a->cond, false); break;
        case 'r': r = pthread_rwlock_rdlock(&a->rw); break;
        case 'w': r = pthread_rwlock_wrlock(&a->rw); break;
        case 'U': r = pthread_rwlock_unlock(&a->rw); break;
        case 'b': r = pthread_barrier_wait(&a->barrier) != 0; break;
        case 's': r = sem_wait(&a->sem); break;
        case 'p': r = sem_post(&a->sem); break;
        case 'R': r = pthread_mutex_lock(&a->robust); break;
        case 'T': r = pthread_mutex_trylock(&a->robust); break;
        case 'n': named = sem_open("/espix-sem", 0); r = named == SEM_FAILED; break;
        case 'N': r = sem_post(named); break;
        case 'x': return 0;
        case 'X': {
            struct job j = { .a = a, .what = 'm', .n = 1 };
            pthread_create(&j.t, NULL, run, &j);
            nap(50);
            return 0;
        }
        }
        printf("%d\n", r);
        fflush(stdout);
    }
    return a == NULL;
}

/* The other one is told, does not answer yet, and does after `then`. */
#define BLOCKS_UNTIL(cmd, then) (tell(cmd), *answer(100) == '\0' && (then) && strcmp(answer(5000), "0") == 0)

static bool both_count(struct all *a, char lock)
{
    const char cmd[] = { 'a', lock, '\0' };
    a->count = 0;
    tell(cmd);
    add(a, lock, TURNS);
    return strcmp(answer(20000), "0") == 0 && a->count == 2 * TURNS;
}

static void processes(void)
{
    struct all *const a = s_all;
    check("the other process", make_all(a) && peer_start("sync-peer"));
    check("a mutex held here is held there", pthread_mutex_lock(&a->mutex) == 0 && atoi((tell("t"), answer(5000))) == EBUSY);
    check("who waits for it there has it once it is free", BLOCKS_UNTIL("l", pthread_mutex_unlock(&a->mutex) == 0) && pthread_mutex_trylock(&a->mutex) == EBUSY);
    struct timespec abs = in_ms(CLOCK_REALTIME, 60);
    check("and not before", pthread_mutex_timedlock(&a->mutex, &abs) == ETIMEDOUT && says("u", "0") && pthread_mutex_lock(&a->mutex) == 0 && pthread_mutex_unlock(&a->mutex) == 0);
    check("an owner is one there too", pthread_mutex_lock(&a->checked) == 0 && atoi((tell("e"), answer(5000))) == EPERM && pthread_mutex_unlock(&a->checked) == 0);
    check("both count under a mutex", both_count(a, 'm'));
    check("under a robust one", both_count(a, 'R'));
    check("under a spinlock", both_count(a, 'p'));
    check("under a semaphore", both_count(a, 's'));
    check("under a write lock", both_count(a, 'w'));

    a->flag = 0;
    check("a condition wakes a wait there", BLOCKS_UNTIL("c", (raise_flag(a, &a->cond, true), true)));
    a->flag = 0;
    struct job j = { .a = a, .what = 'c' };
    pthread_create(&j.t, NULL, run, &j);
    sleepers(a, 1);
    check("and one from there here", says("C", "0") && pthread_join(j.t, NULL) == 0 && j.r == 0);
    check("a reader here keeps a writer there out", pthread_rwlock_rdlock(&a->rw) == 0 && says("r", "0") && says("U", "0") && BLOCKS_UNTIL("w", pthread_rwlock_unlock(&a->rw) == 0));
    check("and a writer there a reader here", pthread_rwlock_tryrdlock(&a->rw) == EBUSY && says("U", "0") && pthread_rwlock_tryrdlock(&a->rw) == 0 && pthread_rwlock_unlock(&a->rw) == 0);
    int serial = 0;
    check("they meet at a barrier", (tell("b"), *answer(100) == '\0') && (serial = pthread_barrier_wait(&a->barrier) != 0, atoi(answer(5000)) + serial == 1));
    check("a semaphore there is posted here", BLOCKS_UNTIL("s", sem_post(&a->sem) == 0) && says("p", "0") && sem_wait(&a->sem) == 0);

    check("a process that ends with a robust mutex leaves it", says("R", "0") && pthread_mutex_trylock(&a->robust) == EBUSY && (tell("x"), waitpid(s_peer.pid, NULL, 0) > 0)
              && pthread_mutex_trylock(&a->robust) == EOWNERDEAD && pthread_mutex_consistent(&a->robust) == 0 && pthread_mutex_unlock(&a->robust) == 0);
    close(s_peer.to);
    close(s_peer.from);
    struct job k = { .a = a, .what = 'k', .n = 100 };
    peer_start("sync-peer");
    check("held again", says("R", "0"));
    pthread_create(&k.t, NULL, run, &k);
    const long t = ms_now();
    check("who waits for it when its owner is killed has it at once", pthread_mutex_lock(&a->robust) == EOWNERDEAD && ms_now() - t < 1000);
    pthread_join(k.t, NULL);
    waitpid(s_peer.pid, NULL, 0);
    close(s_peer.to);
    close(s_peer.from);

    int st = -1;
    long from = ms_now();
    check("one that ends while its thread waits is gone at once", pthread_mutex_lock(&a->mutex) == 0 && peer_start("sync-peer") && (tell("X"), waitpid(s_peer.pid, &st, 0) > 0)
              && WIFEXITED(st) && ms_now() - from < 3000);
    close(s_peer.to);
    close(s_peer.from);
    check("and so is one killed while it waits", peer_start("sync-peer") && (tell("l"), *answer(100) == '\0') && WIFSIGNALED(peer_end(SIGKILL)));
    check("or ended by a signal", peer_start("sync-peer") && (tell("l"), *answer(100) == '\0') && WIFSIGNALED(peer_end(SIGTERM)));
    check("the mutex they waited for is as good as ever", pthread_mutex_unlock(&a->mutex) == 0 && pthread_mutex_lock(&a->mutex) == 0 && pthread_mutex_unlock(&a->mutex) == 0);
    peer_start("sync-peer");
    check("given up as it is, it is lost to all", pthread_mutex_unlock(&a->robust) == 0 && pthread_mutex_lock(&a->robust) == ENOTRECOVERABLE
              && atoi((tell("T"), answer(5000))) == ENOTRECOVERABLE);
}

static void named(void)
{
    struct stat st;
    int v = -1;
    sem_unlink("/espix-sem");
    check("a name there is none of", sem_open("/espix-sem", 0) == SEM_FAILED && errno == ENOENT && sem_open("/a/b", O_CREAT, 0600, 1) == SEM_FAILED && errno == EINVAL);
    umask(022);
    sem_t *const s = sem_open("/espix-sem", O_CREAT, 0640, 2);
    check("a named semaphore", s != SEM_FAILED && sem_getvalue(s, &v) == 0 && v == 2 && stat("/dev/shm/sem.espix-sem", &st) == 0 && (st.st_mode & 0777) == 0640);
    check("is the same one opened again", sem_open("/espix-sem", 0) == s && sem_open("/espix-sem", O_CREAT, 0600, 9) == s && sem_getvalue(s, &v) == 0 && v == 2);
    check("but not a new one", sem_open("/espix-sem", O_CREAT | O_EXCL, 0600, 1) == SEM_FAILED && errno == EEXIST);
    check("the other process posts it", sem_trywait(s) == 0 && sem_trywait(s) == 0 && says("n", "0") && says("N", "0") && sem_wait(s) == 0);
    check("without its name it goes on", sem_unlink("/espix-sem") == 0 && FAILS(ENOENT, sem_unlink("/espix-sem")) && says("N", "0") && sem_wait(s) == 0);
    check("until its last close", sem_close(s) == 0 && sem_close(s) == 0 && sem_post(s) == 0 && sem_close(s) == 0);

    close(open("/dev/shm/espix-a", O_CREAT | O_WRONLY, 0600));
    close(open("/dev/shm/espix-b", O_CREAT | O_WRONLY, 0600));
    check("RENAME_NOREPLACE", FAILS(EEXIST, renameat2(AT_FDCWD, "/dev/shm/espix-a", AT_FDCWD, "/dev/shm/espix-b", RENAME_NOREPLACE)) && unlink("/dev/shm/espix-b") == 0
              && renameat2(AT_FDCWD, "/dev/shm/espix-a", AT_FDCWD, "/dev/shm/espix-b", RENAME_NOREPLACE) == 0 && unlink("/dev/shm/espix-b") == 0);
}

int cmd_sync(const char *self)
{
    signal(SIGPIPE, SIG_IGN);
    check_start("sync", self, FILE_SHARED);
    threads();
    const int fd = open(FILE_SHARED, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (ftruncate(fd, sizeof(struct all)) == 0 && (s_all = map_all(fd)) != NULL) {
        processes();
        named();
        peer_end(0);
    }
    unlink(FILE_SHARED);
    return check_end();
}

#ifdef SYNC_MAIN
int main(int argc, char **argv)
{
    return (argc > 2 && strcmp(argv[1], "sync-peer") == 0) ? sync_peer(argv[2]) : cmd_sync(argv[0]);
}
#endif
