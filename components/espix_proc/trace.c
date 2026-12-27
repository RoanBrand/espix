/*
 * strace: a process's system calls, written down as text.
 *
 * A process is marked before it becomes the program (espix_proc_trace()). The thread that makes a call writes its line, to
 * what descriptor 2 was at the start: what the call is given before it runs, so one that waits is seen waiting, and what
 * it answers after.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

#include "esp_heap_caps.h"

#include "espix_tty.h"
#include "linux_abi.h"
#include "umode_sys.h"

struct espix_trace {
    int           refs;             /* the processes it follows; atomic */
    bool          follow, timed;
    bool          err;              /* the terminal's stderr, not its stdout */
    TaskHandle_t  turn;             /* the thread that is writing; atomic */
    TaskHandle_t  open;             /* the one whose line has no end yet; whoever has the turn may change it */
    espix_um_fd_t out;
};

/*
 * Each call's arguments. Given to it: d a number, D a directory's descriptor, x hex or a pointer, o a mode, f open()'s
 * flags, s a string, v an array of them, t a timespec, and with their length or count next, w bytes, i an iovec, a an
 * address and p pollfds. Its answer, from which on the line waits for the call: r as many bytes as its result, 2 two
 * descriptors. A '.' last is a call that does not return.
 */
static const char s_args[UM_COUNT_][7] = {
    [UM_NONE_] = "xxxxxx",
    [UM_GETCWD] = "rd", [UM_DUP] = "d", [UM_DUP3] = "ddx", [UM_FCNTL] = "ddx", [UM_IOCTL] = "dxx",
    [UM_MKNODAT] = "Dsox", [UM_MKDIRAT] = "Dso", [UM_UNLINKAT] = "Dsx", [UM_STATFS] = "sdx", [UM_FSTATFS] = "ddx",
    [UM_TRUNCATE] = "sdd", [UM_FLOCK] = "dd", [UM_FTRUNCATE] = "ddd", [UM_CHDIR] = "s", [UM_SYMLINKAT] = "sDs",
    [UM_LINKAT] = "DsDsx", [UM_UMOUNT2] = "sx", [UM_MOUNT] = "sssxs", [UM_FACCESSAT] = "Dsd", [UM_FCHMOD] = "do",
    [UM_FCHMODAT] = "Dso", [UM_FCHOWNAT] = "Dsddx", [UM_FCHOWN] = "ddd", [UM_OPENAT] = "Dsfo", [UM_CLOSE] = "d",
    [UM_PIPE2] = "2x", [UM_GETDENTS64] = "dxd", [UM_LLSEEK] = "dddxd", [UM_READ] = "drd", [UM_WRITE] = "dwd",
    [UM_READV] = "dxd", [UM_WRITEV] = "did", [UM_PREAD] = "drddd", [UM_PWRITE] = "dwddd", [UM_READLINKAT] = "Dsrd",
    [UM_FSYNC] = "d", [UM_CAPGET] = "xx", [UM_EXIT] = "d.", [UM_EXIT_GROUP] = "d.", [UM_WAITID] = "ddxx",
    [UM_SET_TID_ADDRESS] = "x", [UM_SET_ROBUST_LIST] = "xd", [UM_GET_ROBUST_LIST] = "dxx", [UM_GETITIMER] = "dx",
    [UM_SETITIMER] = "dxx", [UM_SCHED_SETPARAM] = "dx", [UM_SCHED_SETSCHEDULER] = "ddx",
    [UM_SCHED_GETSCHEDULER] = "d", [UM_SCHED_GETPARAM] = "dx", [UM_SCHED_GETAFFINITY] = "ddx",
    [UM_SCHED_GET_PRIORITY_MAX] = "d", [UM_SCHED_GET_PRIORITY_MIN] = "d", [UM_KILL] = "dd", [UM_TKILL] = "dd",
    [UM_TGKILL] = "ddd", [UM_SIGALTSTACK] = "xx", [UM_RT_SIGSUSPEND] = "xd", [UM_RT_SIGACTION] = "dxxd",
    [UM_RT_SIGPROCMASK] = "dxxd", [UM_RT_SIGPENDING] = "xd", [UM_RT_SIGQUEUEINFO] = "ddx", [UM_RT_SIGTIMEDWAIT] = "xxtd", [UM_SETGID] = "d", [UM_SETUID] = "d", [UM_TIMES] = "x",
    [UM_SETPGID] = "dd", [UM_GETPGID] = "d", [UM_GETSID] = "d", [UM_GETGROUPS] = "dx", [UM_SETGROUPS] = "dx",
    [UM_UNAME] = "x", [UM_UMASK] = "o", [UM_PRCTL] = "dx", [UM_GETCPU] = "xx", [UM_SYSINFO] = "x", [UM_SOCKET] = "dxd",
    [UM_SOCKETPAIR] = "dxd2", [UM_BIND] = "dad", [UM_LISTEN] = "dd", [UM_ACCEPT] = "dxx", [UM_CONNECT] = "dad",
    [UM_GETSOCKNAME] = "dxx", [UM_GETPEERNAME] = "dxx", [UM_SENDTO] = "dwdxad", [UM_RECVFROM] = "drdxxx",
    [UM_SETSOCKOPT] = "dddxd", [UM_GETSOCKOPT] = "dddxx", [UM_SHUTDOWN] = "dd", [UM_SENDMSG] = "dxx",
    [UM_RECVMSG] = "dxx", [UM_BRK] = "x", [UM_MUNMAP] = "xd", [UM_CLONE] = "xxxxx", [UM_EXECVE] = "svx",
    [UM_MMAP] = "xdxxdx", [UM_MPROTECT] = "xdx", [UM_MSYNC] = "xdx", [UM_MINCORE] = "xdx", [UM_MADVISE] = "xdd",
    [UM_ACCEPT4] = "dxxx", [UM_PRLIMIT64] = "ddxx", [UM_RENAMEAT2] = "DsDsx", [UM_GETRANDOM] = "rdx",
    [UM_MEMFD_CREATE] = "sx", [UM_STATX] = "Dsxxx", [UM_CLOCK_GETTIME] = "dx", [UM_CLOCK_SETTIME] = "dt",
    [UM_CLOCK_NANOSLEEP] = "dxtx", [UM_UTIMENSAT] = "Dsxx", [UM_PSELECT6] = "dxxxtx", [UM_PPOLL] = "pdtx",
    [UM_FUTEX] = "xxdtx",
    [UM_GETADDRINFO] = "ssxxd", [UM_GETIFADDRS] = "xd", [UM_VFORK] = "x", [UM_GFX_OPEN] = "dd",
    [UM_GFX_WINDOW] = "sddx", [UM_GFX_CLOSE] = "d", [UM_GFX_SURFACE] = "ddxd", [UM_GFX_SURFACE_FMT] = "ddxdd",
    [UM_GFX_FREE] = "d", [UM_GFX_PRESENT] = "dddddd", [UM_GFX_ATTACH] = "dddddd", [UM_GFX_HINTS] = "ddddd",
    [UM_AUDIO_OPEN] = "x", [UM_AUDIO_WRITE] = "dxd", [UM_AUDIO_CTL] = "ddx", [UM_AUDIO_CLOSE] = "d",
    [UM_GFX_EVENTS] = "d",
};

#define UM_NAME(name, lname, nr) #lname "\0"
static const char s_names[] = ESPIX_SYSCALLS(UM_NAME);

/* The bytes of a buffer that are shown, and the entries of an array. */
#define SHOWN_BYTES 32
#define SHOWN_ITEMS 4

typedef struct {
    size_t n;
    char   b[400];
} line_t;

static void __attribute__((format(printf, 2, 3))) add(line_t *l, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(l->b + l->n, sizeof(l->b) - l->n, fmt, ap);
    va_end(ap);
    l->n = MIN(l->n + (size_t)MAX(n, 0), sizeof(l->b) - 1);
}

static void add_quoted(line_t *l, const char *s, size_t n, bool more)
{
    add(l, "\"");
    for (size_t i = 0; i < n; i++) {
        const unsigned char ch = (unsigned char)s[i];
        const char *const esc = (ch == '\n') ? "\\n" : (ch == '\r') ? "\\r" : (ch == '\t') ? "\\t"
                              : (ch == '"') ? "\\\"" : (ch == '\\') ? "\\\\" : NULL;
        if (esc != NULL) {
            add(l, "%s", esc);
        } else {
            add(l, (ch >= ' ' && ch < 0x7f) ? "%c" : "\\%03o", ch);
        }
    }
    add(l, more ? "\"..." : "\"");
}

static void add_bytes(line_t *l, espix_um_as_t *as, uint32_t va, uint32_t len)
{
    char b[SHOWN_BYTES];
    const uint32_t n = MIN(len, sizeof(b));
    if (espix_um_copyin(as, b, va, n) < 0) {
        add(l, "%#lx", (unsigned long)va);
    } else {
        add_quoted(l, b, n, len > n);
    }
}

static void add_string(line_t *l, espix_um_as_t *as, uint32_t va)
{
    char b[ESPIX_SYS_PATH_MAX];
    const int n = (va != 0) ? espix_um_strin(as, b, va, sizeof(b)) : -EFAULT;
    if (n < 0 && n != -ENAMETOOLONG) {
        add(l, "%#lx", (unsigned long)va);
    } else {
        add_quoted(l, b, (n < 0) ? sizeof(b) : (size_t)n, n < 0);
    }
}

static void add_flags(line_t *l, uint32_t f)
{
    static const struct { uint32_t bit; char name[10]; } k[] = {
        { 0100, "CREAT" }, { 0200, "EXCL" }, { 01000, "TRUNC" }, { 02000, "APPEND" }, { 04000, "NONBLOCK" },
        { 0200000, "DIRECTORY" }, { 0400000, "NOFOLLOW" }, { 02000000, "CLOEXEC" },
    };
    add(l, "%s", ((f & 3) == 0) ? "O_RDONLY" : ((f & 3) == 1) ? "O_WRONLY" : "O_RDWR");
    f &= ~3u;
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (f & k[i].bit) {
            add(l, "|O_%s", k[i].name);
            f &= ~k[i].bit;
        }
    }
    if (f != 0) {
        add(l, "|%#lo", (unsigned long)f);
    }
}

static void add_address(line_t *l, espix_um_as_t *as, uint32_t va, uint32_t len)
{
    uint8_t b[64];
    const uint32_t n = MIN(len, sizeof(b));
    if (n < 2 || espix_um_copyin(as, b, va, n) < 0) {
        add(l, "%#lx", (unsigned long)va);
        return;
    }
    const unsigned family = b[0] | b[1] << 8, port = b[2] << 8 | b[3];
    if (family == 1) {
        /* A name without a file begins with a NUL. */
        const uint32_t end = (n > 2 && b[2] != 0) ? 2 + strnlen((char *)b + 2, n - 2) : n;
        add(l, "{AF_UNIX, ");
        add_quoted(l, (char *)b + 2, end - 2, false);
        add(l, "}");
    } else if (family == 2 && n >= 8) {
        add(l, "{AF_INET, %u.%u.%u.%u:%u}", b[4], b[5], b[6], b[7], port);
    } else {
        add(l, "{%s%u, port %u}", (family == 10) ? "AF_INET6 " : "", family, port);
    }
}

/* An array's entries as `one` shows them, up to SHOWN_ITEMS or the count. */
static void add_array(line_t *l, espix_um_as_t *as, char kind, uint32_t va, uint32_t count)
{
    const uint32_t size = (kind == 'v') ? 4 : 8;
    uint32_t i = 0, w[2] = { 0 };
    add(l, "[");
    for (; i < MIN(count, (uint32_t)SHOWN_ITEMS) && espix_um_copyin(as, w, va + i * size, size) == 0; i++) {
        if (kind == 'v' && w[0] == 0) {
            count = i;
            break;
        }
        add(l, (i > 0) ? ", " : "");
        if (kind == 'v') {
            add_string(l, as, w[0]);
        } else if (kind == 'i') {
            add(l, "{");
            add_bytes(l, as, w[0], w[1]);
            add(l, ", %lu}", (unsigned long)w[1]);
        } else {
            add(l, "{%ld, %#lx}", (long)w[0], (unsigned long)(w[1] & 0xffff));
        }
    }
    add(l, (i < count) ? ", ...]" : "]");
}

/* Argument k of a call, whose result is r once it has one. */
static void add_arg(line_t *l, um_call_t *c, const char *args, int k, int32_t r)
{
    espix_um_as_t *const as = c->p->as;
    const uint32_t v = c->a[k], len = (k < 5) ? c->a[k + 1] : 0;
    int64_t t[2];
    int32_t fds[2];
    switch (args[k]) {
    case 'D':
        if ((int32_t)v == -100) {
            add(l, "AT_FDCWD");
            break;
        }
        /* fall through */
    case 'd':
        add(l, "%ld", (long)(int32_t)v);
        break;
    case 'o':
        add(l, "%#lo", (unsigned long)v);
        break;
    case 'f':
        add_flags(l, v);
        break;
    case 's':
        add_string(l, as, v);
        break;
    case 'w':
        add_bytes(l, as, v, len);
        break;
    case 'v':
        add_array(l, as, 'v', v, UINT32_MAX);
        break;
    case 'i':
    case 'p':
        add_array(l, as, args[k], v, len);
        break;
    case 'a':
        add_address(l, as, v, len);
        break;
    case 'r':
        if (r >= 0) {
            add_bytes(l, as, v, (uint32_t)r);
            break;
        }
        add(l, "%#lx", (unsigned long)v);
        break;
    case '2':
        if (r >= 0 && espix_um_copyin(as, fds, v, sizeof(fds)) == 0) {
            add(l, "[%ld, %ld]", (long)fds[0], (long)fds[1]);
            break;
        }
        add(l, "%#lx", (unsigned long)v);
        break;
    case 't':
        if (v != 0 && espix_um_copyin(as, t, v, sizeof(t)) == 0) {
            add(l, "{%lld.%09ld}", (long long)t[0], (long)(int32_t)t[1]);
            break;
        }
        /* fall through */
    default:
        add(l, "%#lx", (unsigned long)v);
        break;
    }
}

/* How many of a call's arguments are there before it runs. */
static int args_before(const char *args)
{
    return (int)strcspn(args, "r2.");
}

static void add_name(line_t *l, const espix_trace_t *tr, const um_call_t *c, unsigned i, uint32_t nr, bool again)
{
    if (tr->follow) {
        add(l, "[pid %d] ", (int)((c->p->as != NULL) ? c->t->tid : c->t->slot->info.pid));
    }
    const char *name = s_names;
    for (unsigned k = 1; k < i; k++) {
        name += strlen(name) + 1;
    }
    if (i == 0) {
        add(l, again ? "<... syscall_%lu resumed>" : "syscall_%lu(", (unsigned long)nr);
    } else {
        add(l, again ? "<... %s resumed>" : "%s(", name);
    }
}

/*
 * One writes at a time. Not a lock: a handler that runs in the write may leave it for good, and a kill may end it, so a
 * turn that lasts is taken over.
 */
static TaskHandle_t turn_take(espix_trace_t *tr)
{
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    for (TickType_t left = pdMS_TO_TICKS(500); left > 0; left--) {
        TaskHandle_t is = NULL;
        if (__atomic_compare_exchange_n(&tr->turn, &is, self, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || is == self) {
            return self;
        }
        vTaskDelay(1);
    }
    __atomic_store_n(&tr->turn, self, __ATOMIC_RELEASE);
    return self;
}

static void put(espix_trace_t *tr, const line_t *l, TaskHandle_t self)
{
    if (tr->out.kind == ESPIX_UM_FD_FILE) {
        (void)write(tr->out.kfd, l->b, l->n);
    } else {
        (void)(tr->err ? espix_tty_write_err : espix_tty_write)(tr->out.tty, l->b, l->n);
    }
    (void)__atomic_compare_exchange_n(&tr->turn, &self, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

void um_trace_begin(espix_trace_t *tr, um_call_t *c, unsigned i, uint32_t nr)
{
    const char *const args = s_args[i];
    const bool ends = strchr(args, '.') != NULL;
    const TaskHandle_t self = turn_take(tr), was = tr->open;
    line_t l = { 0 };
    tr->open = ends ? NULL : self;
    if (was != NULL) {
        /* Its own is an exec, which had no other end. */
        add(&l, (was == self) ? ") = 0\n" : " <unfinished ...>\n");
    }
    add_name(&l, tr, c, i, nr, false);
    for (int k = 0; k < args_before(args); k++) {
        add(&l, (k > 0) ? ", " : "");
        add_arg(&l, c, args, k, 0);
    }
    add(&l, ends ? ") = ?\n" : "");
    put(tr, &l, self);
}

void um_trace_end(espix_trace_t *tr, um_call_t *c, unsigned i, uint32_t nr, int32_t r, uint32_t us)
{
    const char *const args = s_args[i];
    const TaskHandle_t self = turn_take(tr), was = tr->open;
    line_t l = { 0 };
    tr->open = NULL;
    if (was != self) {
        add(&l, (was != NULL) ? " <unfinished ...>\n" : "");
        add_name(&l, tr, c, i, nr, true);
    }
    for (int k = args_before(args); args[k] != '\0' && args[k] != '.'; k++) {
        add(&l, (k > 0) ? ", " : "");
        add_arg(&l, c, args, k, r);
    }
    if (r < 0 && r > -4096) {
        add(&l, ") = -1 (%s)", strerror((int)-r));
    } else {
        add(&l, (i == UM_MMAP || i == UM_BRK) ? ") = %#lx" : ") = %ld", (long)r);
    }
    if (tr->timed) {
        add(&l, " <%lu.%06lu>", (unsigned long)(us / 1000000), (unsigned long)(us % 1000000));
    }
    add(&l, "\n");
    put(tr, &l, self);
}

espix_trace_t *espix_trace_child(const espix_proc_slot_t *parent)
{
    espix_trace_t *const tr = parent->trace;
    if (tr == NULL || !tr->follow) {
        return NULL;
    }
    __atomic_add_fetch(&tr->refs, 1, __ATOMIC_RELAXED);
    return tr;
}

void espix_trace_drop(espix_proc_slot_t *slot)
{
    espix_trace_t *const tr = slot->trace;
    slot->trace = NULL;
    if (tr != NULL && __atomic_sub_fetch(&tr->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        um_fd_release(&tr->out);
        free(tr);
    }
}

int espix_proc_trace(const char *file, bool follow, bool timed)
{
    espix_proc_slot_t *const slot = espix_proc_self();
    espix_um_thread_t *const t = espix_posix_thread_of(slot);
    espix_trace_t *const tr = (t != NULL) ? heap_caps_calloc(1, sizeof(*tr), MALLOC_CAP_SPIRAM) : NULL;
    if (tr == NULL) {
        return (t == NULL) ? -EINVAL : -ENOMEM;
    }
    um_call_t c = { .t = t, .p = t->proc };
    int32_t fd = 2;
    if (file != NULL) {
        const int kfd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        fd = (kfd >= 0) ? um_fd_add(t->proc, kfd, false) : -errno;
    }
    const espix_um_fd_t *const e = (fd >= 0) ? um_fd_get(t->proc, (uint32_t)fd) : NULL;
    tr->refs   = 1;
    tr->follow = follow;
    tr->timed  = timed;
    tr->err    = e != NULL && e->std == 2;
    int32_t r  = (fd >= 0) ? um_fd_share(&c, (uint32_t)fd, &tr->out) : fd;
    if (file != NULL && fd >= 0) {
        um_fd_close(t->proc, (uint32_t)fd);
    }
    if (r == 0 && tr->out.kind != ESPIX_UM_FD_FILE && tr->out.kind != ESPIX_UM_FD_STD) {
        um_fd_release(&tr->out);
        r = -EINVAL;
    }
    if (r != 0) {
        free(tr);
        return (int)r;
    }
    espix_trace_drop(slot);
    slot->trace = tr;
    return 0;
}
