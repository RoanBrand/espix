/*
 * Queued signals, sigwait() and who may send one: testapp sigs. Nothing here is espix's, so Linux can be asked what the
 * answers are:
 *
 *   cc -DSIGS_MAIN -o sigs tests/app/sigs.c && ./sigs        (not as root, who may signal anybody)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "peer.h"

#define RT (SIGRTMIN + 3)

static volatile int       s_n, s_vals[8], s_sigs[8];
static volatile siginfo_t s_last;

static void on_info(int sig, siginfo_t *in, void *uc)
{
    (void)uc;
    if (s_n < 8) {
        s_sigs[s_n] = sig;
        s_vals[s_n] = in->si_value.sival_int;
    }
    s_n++;
    *(siginfo_t *)&s_last = *in;
}

static long ms_since(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a->tv_sec) * 1000 + (b.tv_nsec - a->tv_nsec) / 1000000;
}

/* A line of /proc/self/status as the mask it holds. */
static unsigned long long status_mask(const char *name)
{
    char line[128];
    unsigned long long v = 0;
    FILE *const f = fopen("/proc/self/status", "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, name, strlen(name)) == 0) {
            sscanf(line + strlen(name), ":%llx", &v);
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return v;
}

#define BIT(sig) (1ULL << ((sig) - 1))

int cmd_sigs(int stranger)
{
    check_start("sigs", NULL, NULL);
    const pid_t me = getpid();
    sigset_t set, old;
    siginfo_t in;
    struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
    sigaction(RT, &sa, NULL);
    sigaction(RT + 1, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);

    sigemptyset(&set);
    sigaddset(&set, RT);
    sigaddset(&set, RT + 1);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);

    /* Three of one, one of the next, and two of an ordinary one, which are one. */
    bool sent = true;
    for (int i = 1; i <= 3; i++) {
        sent &= sigqueue(me, RT, (union sigval){ .sival_int = i * 11 }) == 0;
    }
    sent &= sigqueue(me, RT + 1, (union sigval){ .sival_int = 99 }) == 0;
    sent &= sigqueue(me, SIGUSR1, (union sigval){ .sival_int = 7 }) == 0 && kill(me, SIGUSR1) == 0;
    check("sigqueue()", sent && s_n == 0);
    check("/proc/self/status: blocked and caught", (status_mask("SigBlk") & BIT(SIGUSR1)) && (status_mask("SigBlk") & BIT(RT)) &&
          (status_mask("SigCgt") & BIT(RT)) && !(status_mask("SigIgn") & BIT(SIGUSR1)));
    check("and pending", (status_mask("ShdPnd") & BIT(RT)) && (status_mask("ShdPnd") & BIT(SIGUSR1)));
    sigprocmask(SIG_SETMASK, &old, NULL);
    /* Linux pushes a frame for each before it runs one, so the last taken is the first to run. */
    int sum = 0, usr = 0, next = 0;
    for (int i = 0; i < s_n && i < 8; i++) {
        sum  += (s_sigs[i] == RT) ? s_vals[i] : 0;
        usr  += s_sigs[i] == SIGUSR1;
        next += s_sigs[i] == RT + 1 && s_vals[i] == 99;
    }
    check("each real-time one arrives, an ordinary one once", s_n == 5 && sum == 66 && usr == 1 && next == 1);

    /* sigwaitinfo takes them in order, and no handler runs. */
    sigprocmask(SIG_BLOCK, &set, NULL);
    s_n = 0;
    for (int i = 1; i <= 3; i++) {
        sigqueue(me, RT, (union sigval){ .sival_int = i });
    }
    kill(me, SIGUSR1);
    check("the lowest first", sigwaitinfo(&set, &in) == SIGUSR1 && in.si_code == SI_USER && in.si_pid == me && in.si_uid == getuid());
    bool order = true;
    for (int i = 1; i <= 3; i++) {
        order &= sigwaitinfo(&set, &in) == RT && in.si_value.sival_int == i && in.si_code == SI_QUEUE && in.si_pid == me;
    }
    check("then the queue in order", order && s_n == 0);
    order = raise(RT) == 0 && raise(RT) == 0;
    for (int i = 0; i < 2; i++) {
        order &= sigwaitinfo(&set, &in) == RT && in.si_pid == me;
    }
    check("raise() queues them too", order);
    struct timespec at, dur = { 0, 0 };
    check("sigtimedwait() with none", sigtimedwait(&set, &in, &dur) == -1 && errno == EAGAIN);
    clock_gettime(CLOCK_MONOTONIC, &at);
    dur.tv_nsec = 120000000;
    check("waits its time", sigtimedwait(&set, NULL, &dur) == -1 && errno == EAGAIN && ms_since(&at) >= 119 && ms_since(&at) < 400);
    dur.tv_nsec = 1000000000;
    check("of less than a second's nanoseconds", sigtimedwait(&set, NULL, &dur) == -1 && errno == EINVAL);

    /* An alarm's handler ends the wait of sigwaitinfo, and sigwait goes on past it. */
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);
    alarm(1);
    check("another signal's handler ends it", sigwaitinfo(&set, &in) == -1 && errno == EINTR && s_n == 1 && s_last.si_signo == SIGALRM);
    check("the timer's is the kernel's", s_last.si_code == SI_KERNEL);

    /* sigwait() for a child that sends one, then its end. */
    int got = 0;
    fflush(stdout);
    s_n = 0;
    const pid_t child = vfork();
    if (child == 0) {
        kill(me, SIGUSR1);
        _exit(5);
    }
    check("sigwait()", sigwait(&set, &got) == 0 && got == SIGUSR1);
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {
    }
    for (int i = 0; i < 50 && s_n == 0; i++) {
        usleep(10000);
    }
    check("SIGCHLD says who and what", s_n == 1 && s_last.si_signo == SIGCHLD && s_last.si_pid == child && s_last.si_status == 5 &&
          s_last.si_code == CLD_EXITED);

    /* Twenty that have all ended before the first is waited for. */
    signal(SIGCHLD, SIG_DFL);
    for (int i = 1; i <= 20; i++) {
        if (vfork() == 0) {
            _exit(i);
        }
    }
    usleep(300000);
    int all = 0;
    for (int i = 1; i <= 20; i++) {
        all += (wait(&st) > 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 0;
    }
    check("a child's status is kept until it is waited for", all == 210 && wait(&st) == -1 && errno == ECHILD);

    /* Ignored is not blocked. */
    signal(SIGUSR1, SIG_IGN);
    check("a signal set to be ignored is dropped", sigqueue(me, SIGUSR1, (union sigval){ 0 }) == 0 && !(status_mask("SigCgt") & BIT(SIGUSR1)) &&
          (status_mask("SigIgn") & BIT(SIGUSR1)));

    check("nobody has this pid", kill(999999, 0) == -1 && errno == ESRCH);
    check("sigqueue of no signal", sigqueue(me, 65, (union sigval){ 0 }) == -1 && errno == EINVAL);
    if (stranger > 0) {
        check("another user's process: kill 0", kill(stranger, 0) == -1 && errno == EPERM);
        check("and SIGTERM", kill(stranger, SIGTERM) == -1 && errno == EPERM);
        check("and SIGKILL", kill(stranger, SIGKILL) == -1 && errno == EPERM);
        check("and sigqueue()", sigqueue(stranger, RT, (union sigval){ 0 }) == -1 && errno == EPERM);
    }
    return check_end();
}

#ifdef SIGS_MAIN
#include <stdlib.h>
int main(int argc, char **argv)
{
    return cmd_sigs((argc > 1) ? atoi(argv[1]) : 0);
}
#endif
