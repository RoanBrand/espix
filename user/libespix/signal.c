/* Signals: actions, masks, the timer, and a handler's way back (docs/USER-MODE.md). */
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>

#include "sys.h"

_Static_assert(sizeof(sigset_t) == sizeof(uint64_t), "a mask is the kernel's");
_Static_assert(sizeof(siginfo_t) == sizeof(struct espix_siginfo) &&
               offsetof(siginfo_t, si_addr) == offsetof(struct espix_siginfo, addr) &&
               offsetof(siginfo_t, si_status) == offsetof(struct espix_siginfo, status),
               "siginfo_t is the kernel's");

int sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    struct espix_sigaction k, o;
    if (act != NULL) {
        k = (struct espix_sigaction){ .handler = (uint32_t)(uintptr_t)act->sa_handler,
                                      .flags   = (uint32_t)act->sa_flags,
                                      .mask    = act->sa_mask };
    }
    const long r = espix_sys4(ESPIX_SYS_RT_SIGACTION, sig, act ? &k : NULL, old ? &o : NULL, sizeof(k.mask));
    if (r < 0) {
        return (int)espix_ret(r);
    }
    if (old != NULL) {
        old->sa_handler = (void (*)(int))(uintptr_t)o.handler;
        old->sa_mask    = o.mask;
        old->sa_flags   = (int)o.flags;
    }
    return 0;
}

/* BSD's and glibc's signal(): the handler stays, and an interrupted call restarts. */
void (*signal(int sig, void (*handler)(int)))(int)
{
    struct sigaction act = { .sa_handler = handler, .sa_mask = 0, .sa_flags = SA_RESTART }, old;
    return (sigaction(sig, &act, &old) == 0) ? old.sa_handler : SIG_ERR;
}

int raise(int sig)
{
    return (int)espix_ret(espix_sys2(ESPIX_SYS_TKILL, espix_sys0(ESPIX_SYS_GETTID), sig));
}

int sigaltstack(const stack_t *restrict set, stack_t *restrict old)
{
    return (int)espix_ret(espix_sys2(ESPIX_SYS_SIGALTSTACK, set, old));
}

int killpg(pid_t pgrp, int sig)
{
    return kill(-pgrp, sig);
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    return (int)espix_ret(espix_sys4(ESPIX_SYS_RT_SIGPROCMASK, how, set, old, sizeof(sigset_t)));
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    return (int)-espix_sys4(ESPIX_SYS_RT_SIGPROCMASK, how, set, old, sizeof(sigset_t));
}

int sigpending(sigset_t *set)
{
    return (int)espix_ret(espix_sys2(ESPIX_SYS_RT_SIGPENDING, set, sizeof(sigset_t)));
}

int sigsuspend(const sigset_t *mask)
{
    return (int)espix_ret(espix_sys2(ESPIX_SYS_RT_SIGSUSPEND, mask, sizeof(sigset_t)));
}

int sigtimedwait(const sigset_t *set, siginfo_t *info, const struct timespec *timeout)
{
    struct espix_timespec ts;
    if (timeout != NULL) {
        ts = (struct espix_timespec){ .sec = timeout->tv_sec, .nsec = (int32_t)timeout->tv_nsec };
    }
    return (int)espix_ret(espix_sys4(ESPIX_SYS_RT_SIGTIMEDWAIT, set, info, timeout ? &ts : NULL, sizeof(*set)));
}

int sigwaitinfo(const sigset_t *set, siginfo_t *info)
{
    return sigtimedwait(set, info, NULL);
}

/* Goes on after another signal's handler, as glibc's does. */
int sigwait(const sigset_t *set, int *sig)
{
    long r;
    do {
        r = espix_sys4(ESPIX_SYS_RT_SIGTIMEDWAIT, set, NULL, NULL, sizeof(*set));
    } while (r == -EINTR);
    if (r < 0) {
        return (int)-r;
    }
    *sig = (int)r;
    return 0;
}

int sigqueue(pid_t pid, int sig, const union sigval value)
{
    const siginfo_t info = { .si_signo = sig, .si_code = SI_QUEUE, .si_value = value };
    return (int)espix_ret(espix_sys3(ESPIX_SYS_RT_SIGQUEUEINFO, pid, sig, &info));
}

int pause(void)
{
    sigset_t now;
    sigprocmask(SIG_BLOCK, NULL, &now);
    return sigsuspend(&now);
}

/* The kernel's are Linux's old 32-bit timevals. */
static struct timeval tv_of(int32_t sec, int32_t usec)
{
    return (struct timeval){ .tv_sec = sec, .tv_usec = usec };
}

static void itimer_out(const struct espix_itimerval *k, struct itimerval *v)
{
    v->it_interval = tv_of(k->interval.sec, k->interval.usec);
    v->it_value    = tv_of(k->value.sec, k->value.usec);
}

int setitimer(int which, const struct itimerval *nv, struct itimerval *ov)
{
    struct espix_itimerval k, o;
    if (nv != NULL) {
        k = (struct espix_itimerval){
            .interval = { (int32_t)nv->it_interval.tv_sec, (int32_t)nv->it_interval.tv_usec },
            .value    = { (int32_t)nv->it_value.tv_sec, (int32_t)nv->it_value.tv_usec },
        };
    }
    const long r = espix_sys3(ESPIX_SYS_SETITIMER, which, nv ? &k : NULL, ov ? &o : NULL);
    if (r == 0 && ov != NULL) {
        itimer_out(&o, ov);
    }
    return (int)espix_ret(r);
}

int getitimer(int which, struct itimerval *v)
{
    struct espix_itimerval o;
    const long r = espix_sys2(ESPIX_SYS_GETITIMER, which, &o);
    if (r == 0) {
        itimer_out(&o, v);
    }
    return (int)espix_ret(r);
}

unsigned alarm(unsigned secs)
{
    struct itimerval nv = { .it_value = { .tv_sec = secs } }, ov;
    if (setitimer(ITIMER_REAL, &nv, &ov) != 0) {
        return 0;
    }
    return (unsigned)ov.it_value.tv_sec + (ov.it_value.tv_usec != 0);
}

#if !ESPIX_NOMMU_APP
/* A delivery point for a loop that makes no calls, which an app without an MMU needs: here a handler runs as its signal arrives. */
int espix_sigcheck(void)
{
    return 0;
}
#endif

/* The terminal's size, from whichever standard stream is on it. */
int espix_term_size(int *cols, int *rows)
{
    struct winsize ws;
    for (int fd = 0; fd < 3; fd++) {
        if (ioctl(fd, TIOCGWINSZ, &ws) == 0) {
            *cols = ws.ws_col;
            *rows = ws.ws_row;
            return 0;
        }
    }
    return -1;
}
