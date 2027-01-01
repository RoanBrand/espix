/* Clocks and sleeping. */
#include <errno.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

#include "sys.h"

int clock_gettime(clockid_t clk, struct timespec *ts)
{
    struct espix_timespec e;
    const long r = espix_sys2(ESPIX_SYS_CLOCK_GETTIME, clk, &e);
    if (r < 0) {
        return espix_ret(r);
    }
    ts->tv_sec  = (time_t)e.sec;
    ts->tv_nsec = e.nsec;
    return 0;
}

/* picolibc's counts in hundredths of a second, and CLOCKS_PER_SEC is a million. */
clock_t clock(void)
{
    struct timespec ts;

    return (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0) ? (clock_t)(ts.tv_sec * CLOCKS_PER_SEC + ts.tv_nsec / 1000)
                                                                : (clock_t)-1;
}

/* The caller's own; another's cannot be read. */
int clock_getcpuclockid(pid_t pid, clockid_t *clk)
{
    *clk = CLOCK_PROCESS_CPUTIME_ID;
    return (pid == 0 || pid == getpid()) ? 0 : EPERM;
}

int clock_settime(clockid_t clk, const struct timespec *ts)
{
    const struct espix_timespec e = { .sec = ts->tv_sec, .nsec = (int32_t)ts->tv_nsec };
    return (int)espix_ret(espix_sys2(ESPIX_SYS_CLOCK_SETTIME, clk, &e));
}

int settimeofday(const struct timeval *tv, const struct timezone *tz)
{
    (void)tz;
    const struct timespec ts = { tv->tv_sec, tv->tv_usec * 1000 };
    return clock_settime(CLOCK_REALTIME, &ts);
}

int gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -1;
    }
    tv->tv_sec  = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

/* The error itself, as POSIX has it. */
int clock_nanosleep(clockid_t clk, int flags, const struct timespec *req, struct timespec *rem)
{
    const struct espix_timespec e = { .sec = req->tv_sec, .nsec = (int32_t)req->tv_nsec };
    struct espix_timespec left = { 0 };
    const long r = espix_sys4(ESPIX_SYS_CLOCK_NANOSLEEP, clk, flags, &e, &left);
    if (rem != NULL && !(flags & TIMER_ABSTIME)) {
        rem->tv_sec  = (time_t)left.sec;
        rem->tv_nsec = left.nsec;
    }
    return (int)-r;
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return espix_ret(-clock_nanosleep(CLOCK_REALTIME, 0, req, rem));
}

unsigned sleep(unsigned secs)
{
    struct timespec req = { .tv_sec = secs }, rem = { 0 };
    return (nanosleep(&req, &rem) == 0) ? 0 : (unsigned)rem.tv_sec;
}

int usleep(useconds_t us)
{
    const struct timespec req = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000 };
    return nanosleep(&req, NULL);
}

clock_t times(struct tms *t)
{
    return (clock_t)espix_sys1(ESPIX_SYS_TIMES, t);
}

/* The processor time, which times() counts in hundredths of a second. */
int getrusage(int who, struct rusage *ru)
{
    struct tms t;
    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN) {
        errno = EINVAL;
        return -1;
    }
    (void)times(&t);
    const clock_t user = (who == RUSAGE_SELF) ? t.tms_utime : t.tms_cutime;
    const clock_t sys  = (who == RUSAGE_SELF) ? t.tms_stime : t.tms_cstime;
    *ru = (struct rusage){
        .ru_utime = { user / ESPIX_USER_HZ, (user % ESPIX_USER_HZ) * (1000000 / ESPIX_USER_HZ) },
        .ru_stime = { sys / ESPIX_USER_HZ, (sys % ESPIX_USER_HZ) * (1000000 / ESPIX_USER_HZ) },
    };
    return 0;
}
