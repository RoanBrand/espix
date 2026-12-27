/* Process identity, signals to processes, and the end of one. */
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

pid_t getpid(void)  { return (pid_t)espix_sys0(ESPIX_SYS_GETPID); }
pid_t getppid(void) { return (pid_t)espix_sys0(ESPIX_SYS_GETPPID); }
pid_t gettid(void) { return (pid_t)espix_sys0(ESPIX_SYS_GETTID); }
uid_t getuid(void)  { return (uid_t)espix_sys0(ESPIX_SYS_GETUID); }
uid_t geteuid(void) { return (uid_t)espix_sys0(ESPIX_SYS_GETEUID); }
gid_t getgid(void)  { return (gid_t)espix_sys0(ESPIX_SYS_GETGID); }
gid_t getegid(void) { return (gid_t)espix_sys0(ESPIX_SYS_GETEGID); }
pid_t getpgrp(void) { return (pid_t)espix_sys1(ESPIX_SYS_GETPGID, 0); }

/* The supplementary groups: the kernel's 32-bit ids, in the app's gid_t. */
int getgroups(int size, gid_t list[])
{
    const int n = espix_ret(espix_sys2(ESPIX_SYS_GETGROUPS, 0, NULL));
    if (n <= 0 || size == 0) {
        return n;
    }
    if (size < n) {
        errno = EINVAL;
        return -1;
    }
    uint32_t ids[n];
    const int got = espix_ret(espix_sys2(ESPIX_SYS_GETGROUPS, n, ids));
    for (int i = 0; i < got; i++) {
        list[i] = (gid_t)ids[i];
    }
    return got;
}

int setuid(uid_t uid) { return (int)espix_ret(espix_sys1(ESPIX_SYS_SETUID, uid)); }
int setgid(gid_t gid) { return (int)espix_ret(espix_sys1(ESPIX_SYS_SETGID, gid)); }

/* The kernel refuses a size it cannot take, after asking whether the caller may set them at all. */
int setgroups(int size, const gid_t *list)
{
    uint32_t ids[ESPIX_SYS_NGROUPS_MAX];
    const bool fits = (size >= 0 && size <= ESPIX_SYS_NGROUPS_MAX);
    for (int i = 0; fits && i < size; i++) {
        ids[i] = list[i];
    }
    return (int)espix_ret(espix_sys2(ESPIX_SYS_SETGROUPS, size, fits ? ids : NULL));
}

pid_t getsid(pid_t pid)
{
    return (pid_t)espix_ret(espix_sys1(ESPIX_SYS_GETSID, pid));
}

int kill(pid_t pid, int sig)
{
    return espix_ret(espix_sys2(ESPIX_SYS_KILL, pid, sig));
}

static long mem_pages(int name)
{
    struct espix_sysinfo si;
    if (espix_ret(espix_sys1(ESPIX_SYS_SYSINFO, &si)) < 0) {
        return -1;
    }
    return (long)(((name == _SC_PHYS_PAGES) ? si.totalram : si.freeram) / 4096 * si.mem_unit);
}

long sysconf(int name)
{
    switch (name) {
    case _SC_PHYS_PAGES:
    case _SC_AVPHYS_PAGES:
        return mem_pages(name);
    case _SC_OPEN_MAX:
        return ESPIX_OPEN_MAX;
    case _SC_NGROUPS_MAX:
        return ESPIX_SYS_NGROUPS_MAX;
    case _SC_PAGESIZE:
        return 4096;
    case _SC_NPROCESSORS_ONLN:
    case _SC_NPROCESSORS_CONF:
        return 2;   /* both chips' cores */
    case _SC_CLK_TCK:
        return ESPIX_USER_HZ;   /* /proc's clock, not the kernel's tick */
    case _SC_HOST_NAME_MAX:
        return 64;
    case _SC_GETPW_R_SIZE_MAX:
    case _SC_GETGR_R_SIZE_MAX:
        return 512;
    default:
        errno = EINVAL;
        return -1;
    }
}

#if !ESPIX_NOMMU_APP
/* The heap's end, and the kernel's, a step further on so that few malloc()s call it: a page costs nothing until touched. */
static uintptr_t s_brk, s_top;
#define BRK_STEP 0x4000u

int brk(void *addr)
{
    const uintptr_t to = (uintptr_t)addr;
    if (to < s_brk || to > s_top) {
        uintptr_t want = (to > s_top) ? to + BRK_STEP : to;
        s_top = (uintptr_t)espix_sys1(ESPIX_SYS_BRK, want);
        if (s_top != want) {
            want  = to;
            s_top = (uintptr_t)espix_sys1(ESPIX_SYS_BRK, want);
        }
        if (s_top != want) {
            errno = ENOMEM;
            return -1;
        }
    }
    s_brk = to;
    return 0;
}

void *sbrk(ptrdiff_t incr)
{
    if (s_brk == 0) {
        s_brk = s_top = (uintptr_t)espix_sys1(ESPIX_SYS_BRK, 0);
    }
    const uintptr_t old = s_brk;
    if (incr != 0 && brk((void *)(old + incr)) != 0) {
        return (void *)-1;
    }
    return (void *)old;
}
#endif

_Noreturn void _exit(int status)
{
    espix_sys1(ESPIX_SYS_EXIT_GROUP, status);
    for (;;) {
    }
}

_Noreturn void _Exit(int status) __attribute__((weak, alias("_exit")));

/* Limits on a file: espix's paths and names, its pipes' atomic write, and no disabling character. */
long fpathconf(int fd, int name)
{
    (void)fd;
    switch (name) {
    case _PC_NAME_MAX:
        return 255;
    case _PC_PATH_MAX:
        return ESPIX_SYS_PATH_MAX;
    case _PC_PIPE_BUF:
        return 512;
    case _PC_LINK_MAX:
        return 1;
    case _PC_VDISABLE:
        return 0;
    default:
        errno = EINVAL;
        return -1;
    }
}

long pathconf(const char *path, int name)
{
    (void)path;
    return fpathconf(-1, name);
}

/* No Unix priority exists yet: a read is 0, as Linux gives with errno cleared, and a set is refused. */
int getpriority(int which, id_t who)
{
    (void)which;
    (void)who;
    errno = 0;
    return 0;
}

int setpriority(int which, id_t who, int prio)
{
    (void)which;
    (void)who;
    (void)prio;
    errno = EPERM;
    return -1;
}

/* What espix holds a process to: its descriptor table, and no core file of its own. */
static struct rlimit s_rlim[RLIMIT_NLIMITS];
static bool          s_rlim_set;

static void rlim_init(void)
{
    if (s_rlim_set) {
        return;
    }
    for (int i = 0; i < RLIMIT_NLIMITS; i++) {
        s_rlim[i] = (struct rlimit){ RLIM_INFINITY, RLIM_INFINITY };
    }
    s_rlim[RLIMIT_NOFILE] = (struct rlimit){ ESPIX_OPEN_MAX, ESPIX_OPEN_MAX };
    s_rlim[RLIMIT_CORE]   = (struct rlimit){ 0, 0 };
    s_rlim_set = true;
}

int getrlimit(int resource, struct rlimit *rl)
{
    if (resource < 0 || resource >= RLIMIT_NLIMITS) {
        errno = EINVAL;
        return -1;
    }
    rlim_init();
    *rl = s_rlim[resource];
    return 0;
}

int setrlimit(int resource, const struct rlimit *rl)
{
    if (resource < 0 || resource >= RLIMIT_NLIMITS || rl->rlim_cur > rl->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    rlim_init();
    if (rl->rlim_max > s_rlim[resource].rlim_max) {
        errno = EPERM;
        return -1;
    }
    s_rlim[resource] = *rl;
    return 0;
}

/* Both cores, which any of a process's threads may run on. */
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set)
{
    if (pid != 0 && kill(pid, 0) != 0 && errno == ESRCH) {
        return -1;
    }
    if (size < sizeof(*set)) {
        errno = EINVAL;
        return -1;
    }
    __builtin_memset(set, 0, size);
    CPU_SET(0, set);
    CPU_SET(1, set);
    return 0;
}

extern char **environ;

int clearenv(void)
{
    while (environ != NULL && environ[0] != NULL) {
        const char *eq = __builtin_strchr(environ[0], '=');
        const size_t n = (eq != NULL) ? (size_t)(eq - environ[0]) : __builtin_strlen(environ[0]);
        char name[n + 1];
        __builtin_memcpy(name, environ[0], n);
        name[n] = '\0';
        if (unsetenv(name) != 0) {
            environ[0] = NULL;
        }
    }
    return 0;
}
