/*
 * espix test app -- levers for the test suite to pull.
 *
 * Not an example (apps/hello is that) and not part of the firmware. Every
 * subcommand here exists because something was being checked by hand, usually
 * repeatedly: the process root, the chmod seam that bypasses the VFS, exit
 * statuses reaching the client, and output volume large enough to provoke the
 * SSH transport.
 *
 * Everything it uses has to resolve against the tables the firmware exports at
 * load time, so it doubles as an ABI test: if it loads at all, every symbol
 * below was published.
 *
 * Prints one line per result, machine-readable enough for a shell test to
 * assert on with a substring match and no parsing.
 */

#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <math.h>
#include <pwd.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <sys/syscall.h>
#include <linux/capability.h>
#include <termios.h>
#include <time.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>
#include <utime.h>

#include "espix_gfx.h"

#if ESPIX_UMODE_APP
#include <link.h>
#include <sys/auxv.h>
#endif

/* errno by name where a test would otherwise be asserting on a number, and the
 * distinction between "not there" and "not allowed" is the whole point of
 * several of them. */
static const char *errno_name(int e)
{
    switch (e) {
    case ENOENT:  return "ENOENT";
    case EACCES:  return "EACCES";
    case EPERM:   return "EPERM";
    case EISDIR:  return "EISDIR";
    case EEXIST:  return "EEXIST";
    case ENOTDIR: return "ENOTDIR";
    case EINVAL:  return "EINVAL";
    case ENOMEM:  return "ENOMEM";
    case EINTR:   return "EINTR";
    case ENOSPC:  return "ENOSPC";
    case EROFS:   return "EROFS";
    case EIO:     return "EIO";
    case EBUSY:   return "EBUSY";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    default:      break;
    }

    /*
     * Anything else by number rather than "?".
     *
     * A run failed `chmod <path> ?` under load and that was the whole report:
     * the suite established that chmod had failed and then declined to say why,
     * on a test that only fails under load -- which is exactly the case where
     * nobody can reproduce it afterwards to ask again.
     *
     * Static buffer, because the caller wants a string. This app is
     * single-threaded and prints the result immediately, so the one buffer is
     * enough; a second call before the first is printed would not be.
     */
    static char other[24];
    snprintf(other, sizeof(other), "errno %d", e);
    return other;
}

static int cmd_probe(int argc, char **argv)
{
    for (int i = 0; i < argc; i++) {
        FILE *f = fopen(argv[i], "r");
        if (f != NULL) {
            fclose(f);
            printf("probe %s ok\n", argv[i]);
        } else {
            printf("probe %s %s\n", argv[i], errno_name(errno));
        }
    }
    return 0;
}

static int cmd_chmod(const char *path, const char *octal)
{
    const mode_t mode = (mode_t)strtol(octal, NULL, 8);

    if (chmod(path, mode) == 0) {
        printf("chmod %s ok\n", path);
        return 0;
    }
    printf("chmod %s %s\n", path, errno_name(errno));
    return 1;
}

/* access(2) for each right, utime() to now and to a time of its own, and opendir(): 0 or an errno each. */
static int cmd_may(const char *path)
{
    static const struct { const char *name; int want; } k[] = { { "f", F_OK }, { "r", R_OK }, { "w", W_OK }, { "x", X_OK } };
    printf("may");
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        printf(" %s=%d", k[i].name, (access(path, k[i].want) == 0) ? 0 : errno);
    }
    const struct utimbuf then = { .actime = 1000000000, .modtime = 1000000000 };
    printf(" now=%d", (utime(path, NULL) == 0) ? 0 : errno);
    printf(" then=%d", (utime(path, &then) == 0) ? 0 : errno);
    DIR *const d = opendir(path);
    printf(" dir=%d\n", (d != NULL) ? 0 : errno);
    if (d != NULL) {
        closedir(d);
    }
    return 0;
}

/*
 * Ownership as an app sees it: stat() by path and fstat() by descriptor. The
 * expected uid comes from the suite: this reports, it does not judge.
 */
/*
 * Who the app is, as the ABI answers it. The shell's `id` is the other side of
 * the comparison a suite makes.
 */
static int cmd_id(void)
{
    printf("uid=%u gid=%u euid=%u egid=%u\n", (unsigned)getuid(),
           (unsigned)getgid(), (unsigned)geteuid(), (unsigned)getegid());
    return 0;
}

static int cmd_stat(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        printf("stat %s %s\n", path, errno_name(errno));
        return 1;
    }

    printf("stat %s uid=%u gid=%u\n", path, (unsigned)st.st_uid,
           (unsigned)st.st_gid);

    /* fstat() has no path to answer from, which is where the two part company. */
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat by_fd;
        if (fstat(fd, &by_fd) == 0) {
            printf("fstat %s uid=%u gid=%u\n", path, (unsigned)by_fd.st_uid,
                   (unsigned)by_fd.st_gid);
        }
        close(fd);
    }

    return 0;
}

static int cmd_cd(const char *path)
{
    char cwd[128];

    if (chdir(path) != 0) {
        printf("cd %s %s\n", path, errno_name(errno));
    } else {
        printf("cd %s ok\n", path);
    }
    printf("cwd %s\n", getcwd(cwd, sizeof(cwd)) ? cwd : "(failed)");
    return 0;
}

static int cmd_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (f == NULL) {
        printf("write %s %s\n", path, errno_name(errno));
        return 1;
    }
    fputs(text, f);
    fclose(f);
    printf("write %s ok\n", path);
    return 0;
}

static int cmd_read(const char *path)
{
    FILE *f = fopen(path, "r");

    if (f == NULL) {
        printf("read %s %s\n", path, errno_name(errno));
        return 1;
    }

    char line[256] = { 0 };
    const char *got = fgets(line, sizeof(line), f);
    fclose(f);

    line[strcspn(line, "\r\n")] = '\0';
    printf("read %s [%s]\n", path, got ? line : "");
    return 0;
}

/*
 * Bytes at an offset, hex and ASCII.
 *
 * A file, not a device: espix refuses to open a block node from userland on
 * purpose (see the note on espix_dev_open in dev.c), so `hexdump /dev/sda3`
 * answers EOPNOTSUPP and always will. It was written hoping to read an ext4
 * superblock that way, and could not -- worth knowing before trying again. The
 * driver that *can* read one logs it itself; see log_why_not_mounted() in
 * components/espix_fs/ext.c.
 *
 * open/lseek/read rather than stdio, because lseek is what makes an offset
 * possible at all -- and it is also the call under test when a driver's reads
 * are in doubt, so exercising it here is not incidental.
 */
static int cmd_hexdump(const char *path, const char *off_s, const char *len_s)
{
    /* strtoll, not strtol: off_t is 64 bits now, and an offset past 4 GiB is
     * exactly what this tool gets pointed at. */
    const long long off = strtoll(off_s, NULL, 0);
    const long long len = strtoll(len_s, NULL, 0);

    if (off < 0 || len <= 0 || len > 4096) {
        printf("hexdump: offset >= 0, length 1..4096\n");
        return 2;
    }

    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("hexdump %s %s\n", path, errno_name(errno));
        return 1;
    }

    if (lseek(fd, off, SEEK_SET) != off) {
        printf("hexdump lseek %s\n", errno_name(errno));
        close(fd);
        return 1;
    }

    static unsigned char buf[4096];
    const ssize_t got = read(fd, buf, (size_t)len);
    close(fd);

    if (got < 0) {
        printf("hexdump read %s\n", errno_name(errno));
        return 1;
    }

    for (ssize_t i = 0; i < got; i += 16) {
        printf("%08llx  ", (unsigned long long)(off + i));
        for (int j = 0; j < 16; j++) {
            if (i + j < got) {
                printf("%02x ", buf[i + j]);
            } else {
                printf("   ");
            }
            if (j == 7) {
                printf(" ");
            }
        }
        printf(" |");
        for (int j = 0; j < 16 && i + j < got; j++) {
            const unsigned char c = buf[i + j];
            printf("%c", (c >= 32 && c < 127) ? c : '.');
        }
        printf("|\n");
    }

    printf("hexdump %s %lld bytes at %lld\n", path, (long long)got, off);
    return 0;
}

/*
 * n lines of output, on demand.
 *
 * This is the handle on the `Corrupted MAC` failure in docs/KNOWN-ISSUES.md:
 * it takes an app writing several lines to provoke, and reproducing it used to
 * mean running the example app thirty times and counting. A loop over `out 200`
 * gives a rate in one connection instead -- and, importantly, on a build with
 * no tracing in it, which is what that investigation concluded it needed and
 * never had.
 */
static int cmd_out(const char *count, const char *width)
{
    static const char filler_default[] =
        "the quick brown fox jumps over the lazy dog";
    static const char filler[] =
        "the quick brown fox jumps over the lazy dog, and then does it again "
        "and again and again until the line is as long as it needs to be, "
        "which is the entire point of this particular piece of padding here.";

    const long n = strtol(count, NULL, 10);
    const long w = (width != NULL) ? strtol(width, NULL, 10) : 0;

    /*
     * `width` is what separates two variables that are otherwise welded
     * together.
     *
     * An app's stdout is line-buffered with a 128-byte buffer (see
     * chan_open_stream in ssh_channel.c), so every newline flushes and each
     * line leaves as its own CHANNEL_DATA packet. `out 200` at the default
     * width is therefore ~12KB *and* ~200 packets, and the cliff between 100
     * and 200 could be caused by either.
     *
     * Padding the lines changes bytes without changing packet count, so the two
     * can be measured apart:
     *
     *     out 200        ~12KB, 200 packets   the known-bad case
     *     out 100 120    ~12KB, 100 packets   same bytes, half the packets
     *     out 200 30      ~6KB, 200 packets   same packets, half the bytes
     *
     * setvbuf() would have been the tidier way to do this, and it is not
     * available: neither setvbuf nor fflush is in the loader's exported symbol
     * table, so an app cannot change its own buffering at all.
     */
    for (long i = 0; i < n; i++) {
        if (w <= 0) {
            printf("line %ld of %ld: %s\n", i + 1, n, filler_default);
        } else {
            /* One printf, so one newline and therefore one flush and one
             * packet. The precision does the padding: snprintf would have been
             * the obvious way and is not exported to apps either. */
            long pad = w - 20;

            if (pad < 1) {
                pad = 1;
            }
            if ((size_t)pad > sizeof(filler) - 1) {
                pad = (long)sizeof(filler) - 1;
            }
            printf("line %ld of %ld: %.*s\n", i + 1, n, (int)pad, filler);
        }
    }
    return 0;
}

/*
 * Write to both streams, so a test can tell them apart.
 *
 * An app's stdout and stderr are two separate funopen() streams over the
 * session -- and over SSH they land in CHANNEL_DATA and CHANNEL_EXTENDED_DATA
 * respectively, so this is what proves an app's own fprintf(stderr, ...)
 * reaches the client's stderr rather than being mixed into its output.
 */
static int cmd_both(void)
{
    printf("this-is-stdout\n");
    fflush(stdout);
    fprintf(stderr, "this-is-stderr\n");
    fflush(stderr);
    return 0;
}

/*
 * The same output as `out`, in far fewer packets.
 *
 * An app's stdout is line-buffered with a 128-byte buffer (chan_open_stream in
 * ssh_channel.c), so every newline flushes and each line leaves as its own
 * ~60-byte CHANNEL_DATA packet -- nowhere near the 2048-byte maximum, so
 * nothing batches. `out 200` is therefore ~12KB *and* ~200 packets, and the
 * cliff between 100 and 200 could be either.
 *
 * Full buffering sends the identical bytes in three or four packets, so the two
 * can be told apart. The output must stay byte-for-byte identical to `out` or
 * the comparison measures two things at once.
 */
static int cmd_outbuf(const char *count)
{
    if (setvbuf(stdout, NULL, _IOFBF, 4096) != 0) {
        printf("outbuf: setvbuf failed -- this run would silently measure the "
               "same thing as `out`\n");
        return 1;
    }

    const int rc = cmd_out(count, NULL);

    fflush(stdout);
    return rc;
}

/*
 * Standard input, echoed back with a count.
 *
 * `ssh host 'testapp cat' < file` is what this is for, and it is the check that
 * an app's stdin is real: espix hands the process a funopen() stream over the
 * queue that the connection task fills from CHANNEL_DATA. Before that existed
 * the readfn was NULL, so stdin returned EOF immediately -- which looks exactly
 * like an empty file, hence the byte count rather than only the text.
 */
static int cmd_cat(void)
{
    char          buf[128];
    unsigned long total = 0;

    while (fgets(buf, sizeof(buf), stdin) != NULL) {
        fputs(buf, stdout);
        total += (unsigned long)strlen(buf);
    }

    printf("\ncat: %lu bytes\n", total);
    return 0;
}

/*
 * Signals -- moved here from what used to be apps/sigtest.
 *
 * It lived in apps/ as though it were an example, which meant tools/build-apps.sh
 * built it on every firmware build and shipped it in every rootfs image, and
 * apps/README.md's table never listed it. It is a lever for the test suite, so
 * it belongs beside the others.
 *
 * Almost all of this is ordinary POSIX, which is the point: signal(), getpid()
 * and sleep() mean here what they mean anywhere. A handler runs in this task,
 * synchronously, at the point the app next calls into espix -- and then
 * returns, and execution carries on at the next line.
 *
 * What is not POSIX is espix_sigcheck(), needed only by `sig spin`: POSIX
 * delivers signals asynchronously and espix delivers them when a process calls
 * in, so a loop that blocks on nothing has to say when that is.
 */

/* Set by the handler, read by the loop. sig_atomic_t because that is what a
 * handler may touch, and only flags are set here: the printing happens back in
 * the loop, which is the idiom worth copying. */
static volatile sig_atomic_t s_stop;
static volatile sig_atomic_t s_usr1;
static volatile sig_atomic_t s_last;

/* What 'hold' is holding, so the arena has something to give back when this
 * process ends -- cleanly or at the point of a SIGKILL. */
#define TESTAPP_HOLD_MAX 12
static void *s_hold[TESTAPP_HOLD_MAX];
static int   s_hold_count;

/* espix's delivery point. Only `sig spin` needs it. */
extern bool espix_sigcheck(void);

static void on_signal(int sig)
{
    s_last = sig;

    if (sig == SIGUSR1) {
        s_usr1++;               /* handled and survivable: keep going */
        return;
    }
    s_stop = 1;
}

static const char *signame(int sig)
{
    switch (sig) {
    case SIGTERM: return "SIGTERM";
    case SIGINT:  return "SIGINT";
    case SIGHUP:  return "SIGHUP";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
    default:      return "a signal";
    }
}

static void sig_cleanup(void)
{
    /* Where an app would put its hardware back. Reaching this line at all is
     * the thing being tested: a hard kill never does. */
    printf("sig: cleaning up\n");
    fflush(stdout);
}

static int sig_spin(void)
{
    printf("sig: pid %d, spinning with no blocking call\n", (int)getpid());
    fflush(stdout);

    unsigned long long n = 0;

    for (;;) {
        /* Some work with no call into espix in it. */
        for (int i = 0; i < 200000; i++) {
            n += (unsigned long long)i;
        }

        /* Without this the loop above would be uninterruptible: nothing else
         * here gives espix a chance to run a handler. */
        if (espix_sigcheck() || s_stop) {
            printf("sig: stopping after %llu\n", n);
            sig_cleanup();
            return 0;
        }
    }
}

static int sig_ignore(void)
{
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT,  SIG_IGN);
    signal(SIGHUP,  SIG_IGN);

    printf("sig: pid %d, ignoring SIGTERM/SIGINT/SIGHUP\n", (int)getpid());
    fflush(stdout);

    /*
     * Nothing here ends on its own -- that is the point of this mode. SIGKILL,
     * or the shell's third Ctrl-C, is the only way out. The return below is
     * unreachable and exists because -Werror=return-type asks for it.
     */
    for (;;) {
        (void)sleep(60);
    }

    return 0;
}

static int sig_handlers(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT,  on_signal);
    signal(SIGHUP,  on_signal);
    signal(SIGUSR1, on_signal);

    printf("sig: pid %d, handlers installed\n", (int)getpid());
    fflush(stdout);

    for (;;) {
        /*
         * A long sleep on purpose. Nothing should ever wait 60 seconds here:
         * espix wakes a sleeping process when it signals it, so `left` below
         * reports how much of the sleep was cut short.
         */
        const unsigned left = sleep(60);

        if (s_stop) {
            printf("sig: %s, %u seconds of sleep left\n",
                   signame((int)s_last), left);
            sig_cleanup();
            return 0;
        }

        if (s_usr1) {
            /* The handler already ran, returned, and the sleep returned after
             * it. Carrying on from here is the whole demonstration. */
            printf("sig: SIGUSR1 x%d, %u seconds left; carrying on\n",
                   (int)s_usr1, left);
            fflush(stdout);
            s_usr1 = 0;
            continue;
        }

        printf("sig: slept the full 60s, nothing arrived\n");
        fflush(stdout);
    }
}

/*
 * alarm(): a SIGALRM the process asks for itself, and the only source of that
 * signal. The done-when is that it interrupts sleep(), so this sleeps 60 and
 * reports how long it actually took and whether the handler ran. R-P6.5.
 */
static volatile sig_atomic_t s_alarm_seen;

static void on_alarm(int sig)
{
    (void)sig;
    s_alarm_seen = 1;
}

static int sig_alarm(void)
{
    signal(SIGALRM, on_alarm);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    const unsigned prev = alarm(2);
    sleep(60);                          /* the alarm must cut this short */
    const unsigned left = alarm(0);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    const long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 +
                           (t1.tv_nsec - t0.tv_nsec) / 1000000);

    printf("alarm: seen=%d after %ld ms (prev=%u, left=%u)\n",
           (int)s_alarm_seen, ms, prev, left);
    fflush(stdout);
    return s_alarm_seen ? 0 : 1;
}

extern int espix_term_size(int *cols, int *rows);

static int sig_size(void)
{
    int cols = 0, rows = 0;

    if (espix_term_size(&cols, &rows) != 0) {
        printf("size: no answer\n");
        fflush(stdout);
        return 1;
    }
    printf("size: cols=%d rows=%d\n", cols, rows);
    fflush(stdout);
    return 0;
}

static volatile sig_atomic_t s_winch_seen;
static int s_winch_cols, s_winch_rows;

static void on_winch(int sig)
{
    (void)sig;
    s_winch_seen = 1;
    (void)espix_term_size(&s_winch_cols, &s_winch_rows);
}

/* The handler path, made deterministic: raise it to yourself and reach a
 * delivery point, rather than depend on someone resizing the terminal. */
static int sig_winch(void)
{
    signal(SIGWINCH, on_winch);
    raise(SIGWINCH);
    espix_sigcheck();
    printf("winch: seen=%d cols=%d rows=%d\n",
           (int)s_winch_seen, s_winch_cols, s_winch_rows);
    fflush(stdout);
    return s_winch_seen ? 0 : 1;
}

/* The transport path: wait for a real resize. Resize the terminal while this
 * runs and it prints a line. */
static int sig_winch_wait(void)
{
    signal(SIGWINCH, on_winch);
    printf("winch: waiting for a resize\n");
    fflush(stdout);

    for (int i = 0; i < 30 && !s_winch_seen; i++) {
        sleep(1);
    }
    printf("winch: seen=%d cols=%d rows=%d\n",
           (int)s_winch_seen, s_winch_cols, s_winch_rows);
    fflush(stdout);
    return s_winch_seen ? 0 : 1;
}

static volatile sig_atomic_t s_pipe_seen;

static void on_pipe(int sig)
{
    (void)sig;
    s_pipe_seen = 1;
}

/*
 * The trigger for SIGPIPE is a peer that goes away: a loopback client and
 * server, the server closes, and the client keeps sending until the stack says
 * the connection is gone. The send wrapper is what turns that into a signal.
 */
static int sig_pipe(void)
{
    signal(SIGPIPE, on_pipe);

    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        printf("pipe: no socket\n");
        fflush(stdout);
        return 2;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;

    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(lfd, 1) != 0) {
        printf("pipe: cannot listen\n");
        fflush(stdout);
        close(lfd);
        return 2;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(lfd, (struct sockaddr *)&addr, &alen) != 0) {
        printf("pipe: no port\n");
        fflush(stdout);
        close(lfd);
        return 2;
    }

    const int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0 || connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("pipe: cannot connect\n");
        fflush(stdout);
        close(lfd);
        return 2;
    }

    const int afd = accept(lfd, NULL, NULL);
    if (afd < 0) {
        printf("pipe: cannot accept\n");
        fflush(stdout);
        close(cfd);
        close(lfd);
        return 2;
    }

    close(afd);                         /* the reading end is gone */
    close(lfd);

    int rc = 0, err = 0;
    for (int i = 0; i < 20 && !s_pipe_seen; i++) {
        const char b = 'x';
        rc = send(cfd, &b, 1, 0);
        if (rc < 0) {
            err = errno;
            break;
        }
        usleep(20000);
    }

    espix_sigcheck();                   /* the delivery point */
    printf("pipe: rc=%d errno=%d seen=%d\n", rc, err, (int)s_pipe_seen);
    fflush(stdout);
    close(cfd);
    return s_pipe_seen ? 0 : 1;
}

/*
 * A signal must reach a process blocked in select(), which is the one thing it
 * cannot do through lwIP's own select. The alarm drives it: 60 seconds of
 * select, cut short at 2.
 */
static int sig_select(void)
{
    signal(SIGALRM, on_alarm);

    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        printf("select: no socket\n");
        fflush(stdout);
        return 2;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;

    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(lfd, 1) != 0) {
        printf("select: cannot listen\n");
        fflush(stdout);
        close(lfd);
        return 2;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    /* Nothing will connect, so the listen socket never becomes readable. */
    alarm(2);

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(lfd, &rfds);
    struct timeval tv = { 60, 0 };

    const int rc = select(lfd + 1, &rfds, NULL, NULL, &tv);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    const long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 +
                           (t1.tv_nsec - t0.tv_nsec) / 1000000);

    printf("select: rc=%d errno=%d seen=%d after %ld ms\n",
           rc, errno, (int)s_alarm_seen, ms);
    fflush(stdout);
    close(lfd);
    return (rc < 0 && s_alarm_seen) ? 0 : 1;
}

/* A signal whose action is nothing leaves select() waiting: the alarm at 1 s, ignored, and select runs its 3 s. */
static int sig_select_ignored(void)
{
    signal(SIGALRM, SIG_IGN);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    alarm(1);
    struct timeval tv = { 3, 0 };
    const int rc = select(0, NULL, NULL, NULL, &tv);
    const int err = (rc < 0) ? errno : 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("selign: rc=%d errno=%d after %ld ms\n", rc, err,
           (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
    fflush(stdout);
    return rc == 0 ? 0 : 1;
}

static int ms_since(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (int)((t1.tv_sec - t0->tv_sec) * 1000 +
                 (t1.tv_nsec - t0->tv_nsec) / 1000000);
}

/* Sleep until ms have passed, however often a signal cuts a sleep short. */
static void hold_for_ms(int ms)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (ms_since(&t0) < ms) {
        usleep(50000);
    }
}

/*
 * A signal must not break a lock wait. One thread holds a mutex for three
 * seconds and signals the process after one; the main task is waiting for that
 * mutex the whole time. The signal is only allowed to end waits that are
 * waiting for one, so the lock must arrive -- rc 0, after the holder lets go.
 */
static pthread_mutex_t     s_held_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int        s_held;

static void *hold_and_signal(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_held_lock);
    s_held = 1;
    hold_for_ms(1000);
    kill(getpid(), SIGUSR1);
    hold_for_ms(2000);
    pthread_mutex_unlock(&s_held_lock);
    return NULL;
}

static int sig_mutex(void)
{
    signal(SIGUSR1, on_signal);

    pthread_t t;
    if (pthread_create(&t, NULL, hold_and_signal, NULL) != 0) {
        printf("sig: pthread_create failed\n");
        return 1;
    }
    while (!s_held) {
        usleep(10000);
    }

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int rc = pthread_mutex_lock(&s_held_lock);
    printf("sig: mutex rc=%d after %d ms\n", rc, ms_since(&t0));
    fflush(stdout);
    if (rc == 0) {
        pthread_mutex_unlock(&s_held_lock);
    }
    pthread_join(t, NULL);
    return rc == 0 ? 0 : 1;
}

/*
 * A signal reaches a thread asleep in sleep(), and a join is not a place a
 * signal may end. The thread sleeps 5s; an alarm fires after 1s while the main
 * task waits in pthread_join. The thread's sleep is cut short with its handler
 * run, and the join returns once the thread has, with what it recorded.
 */
static volatile sig_atomic_t s_ts_alarm;
static volatile int          s_ts_ms = -1;
static volatile unsigned     s_ts_left;

static void on_ts_alarm(int sig)
{
    (void)sig;
    s_ts_alarm = 1;
}

static void *sleep_in_thread(void *arg)
{
    (void)arg;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    s_ts_left = sleep(5);
    s_ts_ms   = ms_since(&t0);
    return NULL;
}

static int sig_threadsleep(void)
{
    signal(SIGALRM, on_ts_alarm);

    pthread_t t;
    if (pthread_create(&t, NULL, sleep_in_thread, NULL) != 0) {
        printf("sig: pthread_create failed\n");
        return 1;
    }
    alarm(1);

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_join(t, NULL);
    const int joined = ms_since(&t0);

    printf("sig: thread slept %d ms, %u left, handler %s, join %d ms\n",
           s_ts_ms, s_ts_left, s_ts_alarm ? "ran" : "did not run", joined);
    fflush(stdout);
    return (s_ts_ms >= 0 && s_ts_ms < 4000 && s_ts_alarm) ? 0 : 1;
}

/* kill(0, sig) reaches the caller's own group, the caller included, and the
 * handler runs before kill() returns. */
static volatile sig_atomic_t s_group_seen;

static void on_group(int sig)
{
    (void)sig;
    s_group_seen = 1;
}

static int sig_group(void)
{
    signal(SIGUSR1, on_group);
    const int rc     = kill(0, SIGUSR1);
    const int probe  = kill(-getpgrp(), 0);
    printf("sig: group rc=%d seen=%d probe=%d\n", rc, (int)s_group_seen, probe);
    fflush(stdout);
    return (rc == 0 && s_group_seen && probe == 0) ? 0 : 1;
}

/*
 * What sigaction() promises: SA_SIGINFO's siginfo_t, sa_mask holding a signal
 * raised inside the handler until it returns, SA_RESETHAND; and sigsuspend()
 * and pthread_sigmask(). usleep() is the delivery point an M-mode app needs.
 */
static volatile sig_atomic_t s_act_signo, s_act_order, s_act_inside;
static volatile int s_act_count;

static void on_act_info(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)uc;
    s_act_signo = si->si_signo;
    raise(SIGUSR2);
    s_act_inside = s_act_order;
}

static void on_act_usr2(int sig)
{
    (void)sig;
    s_act_order = 1;
}

static void on_act_count(int sig)
{
    (void)sig;
    s_act_count++;
}

static int sig_action(void)
{
    struct sigaction sa = { .sa_sigaction = on_act_info, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR2);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGUSR2, on_act_usr2);
    raise(SIGUSR1);
    usleep(1000);
    const bool info     = s_act_signo == SIGUSR1;
    const bool deferred = s_act_inside == 0 && s_act_order == 1;

    struct sigaction rh = { .sa_handler = on_act_count, .sa_flags = SA_RESETHAND }, now;
    sigemptyset(&rh.sa_mask);
    sigaction(SIGHUP, &rh, NULL);
    raise(SIGHUP);
    sigaction(SIGHUP, NULL, &now);
    const bool reset = s_act_count == 1 && now.sa_handler == SIG_DFL;

    sigset_t alrm, during, after;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    signal(SIGALRM, on_act_count);
    sigprocmask(SIG_BLOCK, &alrm, NULL);
    alarm(1);
    sigprocmask(SIG_BLOCK, NULL, &during);
    sigdelset(&during, SIGALRM);
    const int rc = sigsuspend(&during), e = errno;
    sigprocmask(SIG_BLOCK, NULL, &after);
    /* One variable for the new mask and the old, as BusyBox's shells pass it. */
    sigset_t both;
    sigemptyset(&both);
    sigprocmask(SIG_SETMASK, &both, &both);
    sigprocmask(SIG_BLOCK, NULL, &during);
    const bool suspend = rc == -1 && e == EINTR && s_act_count == 2 && sigismember(&after, SIGALRM) &&
                         sigismember(&both, SIGALRM) && !sigismember(&during, SIGALRM);

    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    signal(SIGUSR1, on_act_count);
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);
    raise(SIGUSR1);
    usleep(1000);
    const int held = s_act_count;
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
    usleep(1000);
    const bool pmask = held == 2 && s_act_count == 3;

    printf("sig: action: siginfo %d, deferred %d, reset %d, sigsuspend %d, pthread_sigmask %d\n",
           info, deferred, reset, suspend, pmask);
    fflush(stdout);
    return (info && deferred && reset && suspend && pmask) ? 0 : 1;
}

static int s_restart_fd = -1;

static void on_restart(int sig)
{
    (void)sig;
    if (s_restart_fd >= 0) {
        (void)!write(s_restart_fd, "x", 1);
    }
}

/* A caught signal ends a read with EINTR; with SA_RESTART the read goes on, here to what the handler wrote. */
static int sig_restart(void)
{
    const struct itimerval soon = { .it_value.tv_usec = 100000 };
    struct sigaction act = { .sa_handler = on_restart };
    int p[2];
    char c;

    sigemptyset(&act.sa_mask);
    if (pipe(p) != 0) {
        return 1;
    }
    sigaction(SIGALRM, &act, NULL);
    setitimer(ITIMER_REAL, &soon, NULL);
    const bool ended = read(p[0], &c, 1) == -1 && errno == EINTR;
    act.sa_flags = SA_RESTART;
    s_restart_fd = p[1];
    sigaction(SIGALRM, &act, NULL);
    setitimer(ITIMER_REAL, &soon, NULL);
    const bool went_on = read(p[0], &c, 1) == 1;
    printf("sig: read: ended %d, went on %d\n", ended, went_on);
    return !(ended && went_on);
}

/* SIGKILL to its own group, itself included, ends it with 137 and returns nowhere. */
static int sig_killself(void)
{
    kill(0, SIGKILL);
    printf("sig: still here after SIGKILL\n");
    fflush(stdout);
    return 1;
}

#if ESPIX_UMODE_APP
static pthread_t s_thr_ran;
static volatile int s_thr_sig;
static volatile bool s_thr_alt;
static char s_altstack[8192];

static void on_thr_signal(int sig)
{
    char here;
    s_thr_ran = pthread_self();
    s_thr_alt = &here >= s_altstack && &here < s_altstack + sizeof(s_altstack);
    s_thr_sig = sig;
}

static void *thr_wait(void *arg)
{
    const stack_t alt = { .ss_sp = s_altstack, .ss_size = sizeof(s_altstack) };
    *(int *)arg = sigaltstack(&alt, NULL);
    while (s_thr_sig == 0) {
        usleep(10000);
    }
    return NULL;
}

/* pthread_kill() reaches the thread it names, above 31 too, whose handler runs on its alternate stack. */
static int sig_thread(void)
{
    const int sig = 40;
    struct sigaction act = { .sa_handler = on_thr_signal, .sa_flags = SA_ONSTACK };
    pthread_t t;
    int alt = -1;
    if (sigaction(sig, &act, NULL) != 0 || pthread_create(&t, NULL, thr_wait, &alt) != 0) {
        printf("sig: cannot start: errno %d\n", errno);
        return 1;
    }
    usleep(100000);
    const int r = pthread_kill(t, sig);
    pthread_join(t, NULL);
    printf("sigthread: kill %d, signal %d, in that thread %d, sigaltstack %d, on it %d\n", r, s_thr_sig,
           pthread_equal(s_thr_ran, t) != 0, alt, s_thr_alt);
    return 0;
}
#endif

static int cmd_sig(const char *mode)
{
#if ESPIX_UMODE_APP
    if (mode != NULL && strcmp(mode, "thread") == 0) {
        return sig_thread();
    }
#endif
    if (mode == NULL || strcmp(mode, "handlers") == 0) {
        return sig_handlers();
    }
    if (strcmp(mode, "ignore") == 0) {
        return sig_ignore();
    }
    if (strcmp(mode, "spin") == 0) {
        return sig_spin();
    }
    if (strcmp(mode, "alarm") == 0) {
        return sig_alarm();
    }
    if (strcmp(mode, "size") == 0) {
        return sig_size();
    }
    if (strcmp(mode, "winch") == 0) {
        return sig_winch();
    }
    if (strcmp(mode, "winch-wait") == 0) {
        return sig_winch_wait();
    }
    if (strcmp(mode, "pipe") == 0) {
        return sig_pipe();
    }
    if (strcmp(mode, "select") == 0) {
        return sig_select();
    }
    if (strcmp(mode, "selign") == 0) {
        return sig_select_ignored();
    }
    if (strcmp(mode, "mutex") == 0) {
        return sig_mutex();
    }
    if (strcmp(mode, "threadsleep") == 0) {
        return sig_threadsleep();
    }
    if (strcmp(mode, "group") == 0) {
        return sig_group();
    }
    if (strcmp(mode, "killself") == 0) {
        return sig_killself();
    }
    if (strcmp(mode, "restart") == 0) {
        return sig_restart();
    }
    if (strcmp(mode, "action") == 0) {
        return sig_action();
    }
    printf("sig: unknown mode '%s'\n", mode);
    return 2;
}

/*
 * Random changes to a few names under dir, stat() compared with what they should have left after each,
 * and a thread asking all the while: whatever the kernel keeps of a name has to follow it.
 */
#define NM_NAMES 6
static struct {
    char path[2][NM_NAMES][96];     /* in dir a and dir b */
    int  size[2][NM_NAMES];         /* -1: not there */
    int  mode[2][NM_NAMES];
} s_nm;
static volatile bool s_nm_stop;

static void *nm_ask(void *arg)
{
    struct stat st;
    (void)arg;
    for (unsigned i = 0; !s_nm_stop; i++) {
        (void)stat(s_nm.path[i & 1][(i >> 1) % NM_NAMES], &st);
    }
    return NULL;
}

static bool nm_check(const char *after, int seed)
{
    for (int d = 0; d < 2; d++) {
        for (int i = 0; i < NM_NAMES; i++) {
            struct stat st;
            const int r = stat(s_nm.path[d][i], &st), size = s_nm.size[d][i];
            if ((r == 0) != (size >= 0) || (r == 0 && (st.st_size != size ||
                                                       (s_nm.mode[d][i] >= 0 && (int)(st.st_mode & 0777) != s_nm.mode[d][i])))) {
                printf("names: after %s, seed %d: %s is %d, %ld bytes, mode %o; it should be %d, mode %o\n", after, seed,
                       s_nm.path[d][i], r, r == 0 ? (long)st.st_size : -1L, r == 0 ? (unsigned)st.st_mode & 0777 : 0, size,
                       (unsigned)s_nm.mode[d][i]);
                return false;
            }
        }
    }
    return true;
}

static int cmd_names(const char *top, int rounds, int seed)
{
    static const char *const op[] = { "a create", "a write", "a truncate", "a chmod", "an unlink", "a rename", "a directory's rename" };
    char dir[3][64];
    pthread_t t;
    int bad = 0;

    snprintf(dir[0], sizeof(dir[0]), "%s/nm-a", top);
    snprintf(dir[1], sizeof(dir[1]), "%s/nm-b", top);
    snprintf(dir[2], sizeof(dir[2]), "%s/nm-c", top);
    for (int d = 0; d < 2; d++) {
        mkdir(dir[d], 0755);
        for (int i = 0; i < NM_NAMES; i++) {
            snprintf(s_nm.path[d][i], sizeof(s_nm.path[d][i]), "%s/%d", dir[d], i);
            unlink(s_nm.path[d][i]);
            s_nm.size[d][i] = s_nm.mode[d][i] = -1;
        }
    }
    /* FAT keeps no modes. */
    struct stat probe;
    close(open(s_nm.path[0][0], O_WRONLY | O_CREAT, 0644));
    (void)chmod(s_nm.path[0][0], 0600);
    const bool modes = stat(s_nm.path[0][0], &probe) == 0 && (probe.st_mode & 0777) == 0600;
    unlink(s_nm.path[0][0]);
    srand((unsigned)seed);
    const bool asking = pthread_create(&t, NULL, nm_ask, NULL) == 0;
    int k = 0;
    for (; k < rounds && bad == 0; k++) {
        const int what = rand() % 7, d = rand() & 1, i = rand() % NM_NAMES, n = rand() % 3000;
        const char *const p = s_nm.path[d][i];
        int *const size = &s_nm.size[d][i], *const mode = &s_nm.mode[d][i];
        static char junk[3000];
        if (what == 0 || (what == 1 && *size >= 0)) {
            const bool fresh = *size < 0;
            const int fd = open(p, O_WRONLY | O_CREAT | (what == 0 ? O_TRUNC : O_APPEND), 0644);
            *size = (what == 0 ? 0 : *size) + (int)write(fd, junk, (size_t)n);
            if (fresh) {
                *mode = modes ? 0644 : -1;
            }
            bad = !nm_check("a write to an open file", seed);
            close(fd);
        } else if (what == 2 && *size >= 0) {
            truncate(p, n);
            *size = n;
        } else if (what == 3 && *size >= 0 && modes) {
            *mode = (rand() & 1) ? 0600 : 0640;
            chmod(p, (mode_t)*mode);
        } else if (what == 4 && *size >= 0) {
            unlink(p);
            *size = *mode = -1;
        } else if (what == 5 && *size >= 0) {
            const int j = rand() % NM_NAMES;
            if (rename(p, s_nm.path[d ^ 1][j]) == 0) {
                s_nm.size[d ^ 1][j] = *size;
                s_nm.mode[d ^ 1][j] = *mode;
                *size = *mode = -1;
            }
        } else if (what == 6 && rand() % 4 == 0) {
            rename(dir[0], dir[2]);
            rename(dir[1], dir[0]);
            rename(dir[2], dir[1]);
            for (int m = 0; m < NM_NAMES; m++) {
                const int sz = s_nm.size[0][m], md = s_nm.mode[0][m];
                s_nm.size[0][m] = s_nm.size[1][m];
                s_nm.mode[0][m] = s_nm.mode[1][m];
                s_nm.size[1][m] = sz;
                s_nm.mode[1][m] = md;
            }
        }
        bad |= !nm_check(op[what], seed);
    }
    s_nm_stop = true;
    if (asking) {
        pthread_join(t, NULL);
    }
    for (int d = 0; d < 2; d++) {
        for (int i = 0; i < NM_NAMES; i++) {
            unlink(s_nm.path[d][i]);
        }
        rmdir(dir[d]);
    }
    printf("names: %d changes, %s\n", k, bad ? "one not followed" : "every one followed");
    return bad;
}

/* Several buffers in one call, over a pipe and a datagram; a filesystem's size; strsep's empty last field. */
static int cmd_iov(void)
{
    char a[4] = "", b[8] = "", fields[] = "x::";
    struct iovec out[2] = { { "one", 3 }, { "two", 3 } }, in[2] = { { a, 3 }, { b, sizeof(b) } };
    int fds[2];
    if (pipe(fds) != 0) {
        return 1;
    }
    const int w = (int)writev(fds[1], out, 2), r = (int)readv(fds[0], in, 2);
    printf("iov: writev %d, readv %d: %.3s|%.3s\n", w, r, a, b);

    struct sockaddr_in me = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) }, from = { 0 };
    socklen_t len = sizeof(me);
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    const struct msghdr tx = { .msg_name = &me, .msg_namelen = sizeof(me), .msg_iov = out, .msg_iovlen = 2 };
    struct msghdr rx = { .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = in, .msg_iovlen = 2 };
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    if (bind(s, (struct sockaddr *)&me, sizeof(me)) != 0 || getsockname(s, (struct sockaddr *)&me, &len) != 0) {
        printf("iov: no socket: errno %d\n", errno);
        return 1;
    }
    const int sent = (int)sendmsg(s, &tx, 0), got = (int)recvmsg(s, &rx, 0);
    printf("iov: sendmsg %d, recvmsg %d: %.3s|%.3s, from itself %d\n", sent, got, a, b, from.sin_port == me.sin_port);

    struct statvfs v = { 0 };
    const int st = statvfs("/", &v);
    printf("iov: statvfs %d, size %d\n", st, v.f_blocks > 0 && v.f_bfree <= v.f_blocks);

    char *p = fields;
    (void)strsep(&p, ":");
    (void)strsep(&p, ":");
    const char *const last = strsep(&p, ":");
    printf("iov: strsep's last field %s\n", last == NULL ? "NULL" : *last == '\0' ? "empty" : last);

    /* A line that fills a buffer to a round size, and a last one without its newline. */
    static const char text[] = "fifteen letters\n\nend";
    FILE *const f = fmemopen((void *)text, sizeof(text) - 1, "r");
    char  *line = NULL;
    size_t room = 0;
    printf("iov: getline");
    for (int i = 0; f != NULL && i < 5; i++) {
        const ssize_t n = getline(&line, &room, f);
        printf(" %d%s", (int)n, (n > 0 && (strlen(line) != (size_t)n || room <= (size_t)n)) ? "!" : "");
    }
    printf("\n");
    fclose(f);
    free(line);

    /* A stream into memory: empty, grown past any buffer, and written over from its start. */
    char  *mem = NULL;
    size_t size = 1;
    FILE  *m = open_memstream(&mem, &size);
    fflush(m);
    printf("iov: memstream %d%s", (int)size, mem != NULL ? mem : "none");
    for (int i = 0; i < 1000; i++) {
        fprintf(m, "%04d ", i);
    }
    fflush(m);
    printf(" %d %d %.4s", (int)size, (int)strlen(mem), mem + 4995);
    fseek(m, 0, SEEK_SET);
    fputs("over", m);
    fclose(m);
    printf(" %d %.9s\n", (int)size, mem);
    free(mem);
    return 0;
}

/*
 * Read stdin to the end and report how much arrived.
 *
 * This is the only thing that exercises the inbound path espix gained with a
 * process stdin -- chan_pump -> pending -> drain_pending_to_stdin -> stream
 * buffer -> chan_stream_read. scp reaches none of it: an sftp channel gets no
 * stdin queue at all, so the throughput suite's scp measurements would pass
 * with that whole path broken.
 *
 * The buffer is large deliberately. malloc above
 * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (16384) is served from PSRAM, so asking
 * for 64KB keeps this off the internal heap without the app naming a capability
 * it has no ABI for -- and it makes each fread a real block read rather than a
 * measurement of per-call overhead.
 *
 * The count is the point as much as the speed: a transfer that ends early is a
 * failure, and without it a truncated read looks like a fast one.
 */
static int cmd_sink(void)
{
    enum { SINK_BUF = 64 * 1024 };

    char *buf = malloc(SINK_BUF);
    if (buf == NULL) {
        printf("sink: out of memory\n");
        return 1;
    }

    unsigned long total = 0;
    for (;;) {
        const size_t got = fread(buf, 1, SINK_BUF, stdin);
        if (got == 0) {
            break;
        }
        total += (unsigned long)got;
    }

    free(buf);
    printf("sink: %lu bytes\n", total);
    return 0;
}

/*
 * The environment, from the app's side of the ABI.
 *
 * `env get NAME` is the assertion that matters: it must reach espix's getenv
 * and not libc's. A variable exported by the session is in the process's own
 * copy and *not* in the firmware's global `environ`, so a value coming back
 * here proves which implementation answered -- libc's would print nothing.
 *
 * `env set NAME=value` then `env get NAME` proves the app can change its own
 * copy, and the shell checking afterwards proves the change did not leak back.
 */
static int cmd_env(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[0], "get") == 0) {
        const char *v = getenv(argv[1]);
        printf("env %s=%s\n", argv[1], (v != NULL) ? v : "(unset)");
        return (v != NULL) ? 0 : 1;
    }

    if (argc > 1 && strcmp(argv[0], "set") == 0) {
        char *eq = strchr(argv[1], '=');
        if (eq == NULL) {
            printf("env: set wants NAME=value\n");
            return 2;
        }
        *eq = '\0';
        if (setenv(argv[1], eq + 1, 1) != 0) {
            printf("env: setenv failed\n");
            return 1;
        }
        const char *v = getenv(argv[1]);
        printf("env %s=%s\n", argv[1], (v != NULL) ? v : "(unset)");
        return 0;
    }

    if (argc > 1 && strcmp(argv[0], "unset") == 0) {
        (void)unsetenv(argv[1]);
        const char *v = getenv(argv[1]);
        printf("env %s=%s\n", argv[1], (v != NULL) ? v : "(unset)");
        return (v == NULL) ? 0 : 1;
    }

    printf("env: want get|set|unset\n");
    return 2;
}

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/*
 * The published ABI, called by name.
 *
 * Two failures look identical from outside and are not: a symbol missing from
 * the tables stops an app loading at all, and one published over a stub loads
 * and then answers ENOSYS. This calls what the tables claim and prints the
 * answers, so a suite can tell the second from the first -- which is the case
 * the notes on isatty() and access() are about.
 *
 * Nothing here reads stdin. getchar() and getc() are published, but with no
 * stdin on the channel they block, and fgetc() on a file is the same libc path;
 * so they are exercised through the file below rather than left untested or
 * hanging.
 */
#if ESPIX_UMODE_APP
int main(int argc, char **argv);

static int dl_one(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    bool tls = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        tls |= info->dlpi_phdr[i].p_type == PT_TLS;
    }
    printf("dl: %s at 0x%08lx, %u headers%s\n", info->dlpi_name[0] ? info->dlpi_name : "the executable",
           (unsigned long)info->dlpi_addr, (unsigned)info->dlpi_phnum, tls ? ", TLS" : "");
    return 0;
}

/* What the kernel started this process with: its auxv, and each object it loaded. */
static int cmd_dl(void)
{
    printf("dl: pagesz %lu, hwcap 0x%lx, entry 0x%08lx, main 0x%08lx\n", getauxval(AT_PAGESZ),
           getauxval(AT_HWCAP), getauxval(AT_ENTRY), (unsigned long)(uintptr_t)main);
    return dl_iterate_phdr(dl_one, NULL);
}
#endif

static int cmd_abi(const char *path)
{
    char buf[] = "one:two:three";
    char *save = NULL;
    const char *t1 = strtok_r(buf, ":", &save);
    const char *t2 = strtok_r(NULL, ":", &save);
    const char *t3 = strtok_r(NULL, ":", &save);

    printf("abi strtok=%s,%s,%s strspn=%u pbrk=%c memchr=%c strnlen=%u,%u\n",
           t1 ? t1 : "(null)", t2 ? t2 : "(null)", t3 ? t3 : "(null)",
           (unsigned)strspn("...abc", "."), *strpbrk("abc-def", "-"),
           *(const char *)memchr("xyz", 'y', 3), (unsigned)strnlen("abcde", 4),
           (unsigned)strnlen("abcde", 6));

    char *dup = strndup("truncated", 5);
    printf("abi strndup=%s atol=%ld atoll=%lld labs=%ld llabs=%lld\n",
           dup ? dup : "(null)", atol("42"), atoll("99"), labs(-7), llabs(-7));
    free(dup);

    static const int keys[] = { 10, 20, 30, 40 };
    const int want = 30;
    const int *found = bsearch(&want, keys, 4, sizeof(keys[0]), cmp_int);

    int i1 = 0, i2 = 0;
    sscanf("12 34", "%d %d", &i1, &i2);

    /* Determinism as a property rather than a value: the sequence rand()
     * produces for a seed is the implementation's business, that it repeats for
     * the same seed is not. */
    srand(1);
    const int r1 = rand();
    srand(1);
    const int r2 = rand();
    printf("abi sscanf=%d,%d bsearch=%d rand=%s\n", i1, i2, found ? *found : -1,
           (r1 == r2) ? "repeatable" : "not-repeatable");

    /* A fixed instant through gmtime, so the text does not depend on the
     * device's timezone -- the whole point of asserting on it. */
    const time_t t0 = 0;
    const struct tm *g = gmtime(&t0);
    char asc[32] = "(null)";
    if (g != NULL && asctime_r(g, asc) != NULL) {
        asc[strcspn(asc, "\n")] = '\0';
    }
    char ctbuf[32];
    printf("abi asctime=%s ctime=%s\n", asc,
           (ctime_r(&t0, ctbuf) != NULL) ? "ok" : "null");

    /*
     * errno across the boundary, and strerror to name it. A failed fopen is how
     * an app normally gets here, so this is the property the other commands lean
     * on: the errno an app reads after a syscall is the one espix's layer set.
     *
     * And perror(), which has to reach *this process's* stderr.
     */
    FILE *missing = fopen("/nonexistent-abi-probe", "r");
    const int open_err = errno;
    printf("abi errno=%s strerror=%s\n", errno_name(open_err), strerror(open_err));
    fflush(stdout);
    errno = open_err;
    perror("abi perror");
    if (missing != NULL) {
        fclose(missing);
    }

    /*
     * ctype through the macros, on characters the compiler cannot see. Each
     * macro indexes a table from an offset into it, which reaches the app as a
     * relocation with an addend -- and elf_loader's Xtensa port once dropped
     * that addend, so on the S3 islower('a') answered no and toupper() was the
     * identity (docs/UPSTREAM.md).
     */
    volatile char lc = 'a', dg = '7', sp = ' ';
    printf("abi ctype=%d%d%d%d toupper=%c\n", islower(lc) != 0, isupper(lc) != 0,
           isdigit(dg) != 0, isspace(sp) != 0, toupper(lc));

    FILE *f = fopen(path, "r");
    if (f == NULL) {
        printf("abi fs=%s\n", errno_name(errno));
        return 1;
    }
    const int fd = fileno(f);
    const int ch = fgetc(f);
    ungetc(ch, f);
    const int again = fgetc(f);

    /* The same descriptor through the other door. One close, not two: fdopen
     * does not take a copy of it. */
    FILE *by_fd = fdopen(fd, "r");
    printf("abi fs=ok fd=%d fgetc=%c ungetc=%s fdopen=%s\n", fd,
           (ch == EOF) ? '?' : (char)ch, (again == ch) ? "ok" : "differs",
           (by_fd != NULL) ? "ok" : "null");
    if (by_fd != NULL) {
        fclose(by_fd);
    } else {
        fclose(f);
    }

    const struct utimbuf when = { .actime = t0 + 1000, .modtime = t0 + 1000 };
    printf("abi utime=%s\n", (utime(path, &when) == 0) ? "ok" : errno_name(errno));

    return 0;
}

/*
 * Both truncates, because they are different calls: truncate(2) takes a path and
 * goes through the VFS's own op, and ftruncate(2) takes the open handle's. Nothing
 * in the suite reached either -- cp truncates by opening with O_TRUNC, which is the
 * open path -- so this is the only thing that calls them.
 *
 * The second length is half the first, so a listing says which one landed.
 */
static int cmd_truncate(const char *path, const char *len_s)
{
    const long long len = strtoll(len_s, NULL, 10);

    if (len <= 0) {
        printf("truncate: length > 0\n");
        return 2;
    }

    if (truncate(path, (off_t)len) != 0) {
        printf("truncate %s %lld %s\n", path, len, errno_name(errno));
        return 1;
    }
    printf("truncate %s %lld ok\n", path, len);

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        printf("ftruncate %s open %s\n", path, errno_name(errno));
        return 1;
    }

    const long long half = len / 2;

    if (ftruncate(fd, (off_t)half) != 0) {
        printf("ftruncate %s %lld %s\n", path, half, errno_name(errno));
        close(fd);
        return 1;
    }
    printf("ftruncate %s %lld ok\n", path, half);
    close(fd);

    return 0;
}

static bool holds(int fd, const char *want)
{
    char got[32] = "";
    const ssize_t n = pread(fd, got, sizeof(got) - 1, 0);
    return n == (ssize_t)strlen(want) && memcmp(got, want, (size_t)n) == 0;
}

static bool file_holds(const char *path, const char *want)
{
    const int fd = open(path, O_RDONLY);
    const bool ok = fd >= 0 && holds(fd, want);
    close(fd);
    return ok;
}

#define put(fd, str) (write((fd), (str), strlen(str)) == (ssize_t)strlen(str))
#define EXPECT(what, cond) \
    do { if (!(cond)) { printf("openfile: %s: failed, last error %s\n", what, errno_name(errno)); return 1; } } while (0)

static ino_t listed_ino(const char *dir, const char *name)
{
    DIR *const d = opendir(dir);
    ino_t ino = 0;
    for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        ino = (strcmp(e->d_name, name) == 0) ? e->d_ino : ino;
    }
    if (d != NULL) {
        closedir(d);
    }
    return ino;
}

/* What Linux promises about files that are open, in a directory of the caller's choosing. */
static int cmd_openfile(const char *dir)
{
    char a[96], b[96];
    struct stat st, named;
    snprintf(a, sizeof(a), "%s/of-a", dir);
    snprintf(b, sizeof(b), "%s/of-b", dir);
    unlink(a);
    unlink(b);

    const int r  = open(a, O_RDONLY | O_CREAT, 0644);
    const int w1 = open(a, O_WRONLY | O_APPEND);
    const int w2 = open(a, O_WRONLY | O_APPEND);
    EXPECT("opens", r >= 0 && w1 >= 0 && w2 >= 0);
    EXPECT("two appenders", put(w1, "one,") && put(w2, "two,") && put(w1, "three"));
    EXPECT("a reader that was there first", holds(r, "one,two,three"));
    EXPECT("its size by name", stat(a, &st) == 0 && st.st_size == 13 && st.st_nlink == 1);
    char c[4] = "";
    EXPECT("a position each", read(r, c, 3) == 3 && lseek(w1, 0, SEEK_CUR) == 13 && lseek(r, 0, SEEK_CUR) == 3);
    EXPECT("the mode, by descriptor", fstat(r, &st) == 0 && stat(a, &named) == 0 && st.st_mode == named.st_mode &&
                                      st.st_uid == named.st_uid);
    EXPECT("a chmod by descriptor", (fchmod(r, 0600) == 0) ? stat(a, &st) == 0 && (st.st_mode & 07777) == 0600
                                                           : errno == EACCES || errno == EPERM);     /* FAT keeps no modes */
    const struct timespec when[2] = { { .tv_sec = 1000000000 }, { .tv_sec = 1000000000 } };
    EXPECT("times by descriptor", futimens(w1, when) == 0 && stat(a, &st) == 0 && st.st_mtime == 1000000000);
    EXPECT("flags", fcntl(w1, F_GETFL) == (O_WRONLY | O_APPEND) && fcntl(w1, F_SETFL, O_NONBLOCK) == 0 &&
                    fcntl(w1, F_GETFL) == (O_WRONLY | O_NONBLOCK));
    EXPECT("a write to a reader", write(r, "x", 1) == -1 && errno == EBADF);
    EXPECT("a read from a writer", read(w1, c, 1) == -1 && errno == EBADF);
    EXPECT("a truncate by a reader", ftruncate(r, 0) == -1 && errno == EINVAL);
    EXPECT("O_EXCL", open(a, O_RDWR | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST);
    close(w2);

    EXPECT("a rename", rename(a, b) == 0 && access(a, F_OK) != 0);
    EXPECT("a write after it", pwrite(w1, "ONE", 3, 0) == 3 && file_holds(b, "ONE,two,three"));

    EXPECT("a removal", unlink(b) == 0 && access(b, F_OK) != 0);
    EXPECT("the file after it", put(w1, "!") && holds(r, "ONE,two,three!"));
    EXPECT("no name left", fstat(r, &st) == 0 && st.st_nlink == 0);
    int n = open(b, O_RDWR | O_CREAT, 0644);
    EXPECT("a new file by that name", n >= 0 && put(n, "new") && holds(r, "ONE,two,three!") && file_holds(b, "new"));
    close(r);
    close(w1);

    int t = open(a, O_WRONLY | O_CREAT, 0644);
    EXPECT("a file to replace it", put(t, "newer") && close(t) == 0);
    EXPECT("an inode number each", stat(a, &st) == 0 && stat(b, &named) == 0 && st.st_ino != 0 && st.st_ino != named.st_ino);
    EXPECT("the same in a listing", listed_ino(dir, "of-a") == st.st_ino && listed_ino(dir, "of-b") == named.st_ino);
    EXPECT("and by descriptor", fstat(n, &st) == 0 && st.st_ino == named.st_ino);
    EXPECT("a rename over it", rename(a, b) == 0 && holds(n, "new") && file_holds(b, "newer"));
    close(n);

    n = open(b, O_RDWR);
    EXPECT("a hole", pwrite(n, "end", 3, 5000) == 3 && fstat(n, &st) == 0 && st.st_size == 5003);
    static char hole[5003];
    bool zeros = pread(n, hole, sizeof(hole), 0) == (ssize_t)sizeof(hole);
    for (int i = 5; i < 5000; i++) {
        zeros = zeros && hole[i] == 0;
    }
    EXPECT("zeros in it", zeros && memcmp(hole + 5000, "end", 3) == 0);
    EXPECT("O_TRUNC with it open", (t = open(b, O_WRONLY | O_TRUNC)) >= 0 && fstat(n, &st) == 0 && st.st_size == 0);
    close(t);
    close(n);

    unlink(b);
    char hidden[96];
    snprintf(hidden, sizeof(hidden), "%s/.unlinked", dir);
    EXPECT("nothing left behind", access(b, F_OK) != 0 && access(hidden, F_OK) != 0 && access("/.unlinked", F_OK) != 0);
    printf("openfile ok\n");
    return 0;
}

/*
 * Hold memory the arena gave us, so a test can watch it be returned.
 *
 * hold <secs> <bytes>... allocates one block per size and, when secs is not
 * zero, sleeps with them held -- long enough for another connection to see the
 * process in ps and kill it. A SIGKILL must return the PSRAM exactly as a
 * clean exit does: that is the Doom leak, in miniature, and the whole point of
 * R-P1.2. Each block is touched at both ends so nothing can be deferred.
 *
 * More than one size is how the test forces a second region: the first block
 * sizes the first region, and a later, larger request cannot fit inside it.
 */
static int cmd_hold(int argc, char **argv)
{
    const unsigned secs = (unsigned)strtoul(argv[0], NULL, 10);

    s_hold_count = 0;
    size_t total = 0;

    for (int i = 1; i < argc && s_hold_count < TESTAPP_HOLD_MAX; i++) {
        const size_t want = (size_t)strtoul(argv[i], NULL, 10);
        void *const  p    = malloc(want);
        if (p == NULL) {
            printf("hold: malloc(%u) returned NULL\n", (unsigned)want);
            break;
        }
        memset(p, 1, want);     /* held, not just reserved: a U-mode app's untouched pages cost nothing */
        s_hold[s_hold_count++] = p;
        total += want;
    }

    printf("held %d block(s), %u bytes\n", s_hold_count, (unsigned)total);
    fflush(stdout);

    if (s_hold_count != argc - 1) {
        return 1;
    }

    for (unsigned t = 0; t < secs; t++) {
        sleep(1);
    }

    for (int i = 0; i < s_hold_count; i++) {
        free(s_hold[i]);
        s_hold[i] = NULL;
    }
    s_hold_count = 0;
    printf("released\n");
    return 0;
}

/*
 * Free, from a thread the app made, memory its main task allocated.
 *
 * This is the one arena path that cannot be reasoned about from the main task.
 * An espix process is identified by the task that entered app_main(), so a
 * thread made with pthread_create() has no slot -- and a free() from it must
 * still find the region, or it would hand a region pointer to the global heap:
 * corruption rather than a leak. The lookup is by address alone.
 */
static void *free_in_thread(void *arg)
{
    free(arg);
    return NULL;
}

static int cmd_holdthread(const char *bytes_s)
{
    const size_t want = (size_t)strtoul(bytes_s, NULL, 10);
    void *const   p    = malloc(want);
    if (p == NULL) {
        printf("holdthread: malloc(%u) returned NULL\n", (unsigned)want);
        return 1;
    }
    ((volatile char *)p)[0]        = 1;
    ((volatile char *)p)[want - 1] = 1;

    pthread_t t;
    const int rc = pthread_create(&t, NULL, free_in_thread, p);
    if (rc != 0) {
        printf("holdthread: pthread_create failed (%d)\n", rc);
        return 1;
    }
    pthread_join(t, NULL);

    printf("freed in a thread\n");
    return 0;
}

/*
 * Allocate and return without freeing any of it.
 *
 * This is the case the arena exists for, and the one a test has to prove
 * directly: an app that exits -- or is killed -- holding memory must not have
 * to give it back itself. Before R-P1.2 nothing recorded what an app took, so
 * two Doom runs left 571 KB of a 13.2 MB pool free and only a reboot returned
 * it. This is that, in miniature and on purpose.
 */
static int cmd_leak(int argc, char **argv)
{
    size_t total = 0;

    for (int i = 0; i < argc && i < TESTAPP_HOLD_MAX; i++) {
        const size_t want = (size_t)strtoul(argv[i], NULL, 10);
        void *const  p    = malloc(want);
        if (p == NULL) {
            printf("leak: malloc(%u) returned NULL\n", (unsigned)want);
            return 1;
        }
        ((volatile char *)p)[0]        = 1;
        ((volatile char *)p)[want - 1] = 1;
        total += want;
    }

    printf("leaked %u bytes, returning without freeing\n", (unsigned)total);
    return 0;
}

/*
 * Allocate, in a thread, and never free it -- not even from the thread.
 *
 * This is R-P1.10's whole point. R-P1.2 gave the process an arena, and a
 * thread's free() already found it by address; its malloc() did not, because
 * the allocator looks the process up by the task that entered app_main(), and a
 * thread is a different task. Before this the block below went to the global
 * heap, unowned, and was still there after the process ended.
 */
static void *alloc_and_abandon(void *arg)
{
    const size_t want = (size_t)arg;
    void *const  p    = malloc(want);
    if (p != NULL) {
        ((volatile char *)p)[0]        = 1;
        ((volatile char *)p)[want - 1] = 1;
    }
    printf("thread allocated %u bytes, not freeing\n", (unsigned)want);
    return NULL;
}

static int cmd_leakthread(const char *bytes_s)
{
    const size_t want = (size_t)strtoul(bytes_s, NULL, 10);

    pthread_t t;
    const int rc = pthread_create(&t, NULL, alloc_and_abandon, (void *)want);
    if (rc != 0) {
        printf("leakthread: pthread_create failed (%d)\n", rc);
        return 1;
    }
    pthread_join(t, NULL);

    printf("thread done, process returning without freeing\n");
    return 0;
}

/*
 * Threads that coordinate, and a thread that can talk.
 *
 * Four threads each add to one counter under a mutex, so the total checks
 * mutual exclusion rather than arithmetic -- a broken lock loses updates. Each
 * thread also prints, which before R-P1.10 went to the UART instead of the
 * session: a new thread's reent carries the console's stdout, not the process's.
 */
static pthread_mutex_t s_bump_lock;
static int             s_bumped;
static pthread_t       s_bumper;

static void *bump_counter(void *arg)
{
    const int n = (int)(intptr_t)arg;

    s_bumper = pthread_self();
    printf("thread running for %d\n", n);
    for (int i = 0; i < n; i++) {
        pthread_mutex_lock(&s_bump_lock);
        s_bumped++;
        pthread_mutex_unlock(&s_bump_lock);
    }
    return NULL;
}

static int cmd_threaded(const char *count_s)
{
    enum { THREADS = 4 };

    const int n = (int)strtol(count_s, NULL, 10);
    if (n <= 0) {
        printf("threaded: count must be positive\n");
        return 1;
    }

    pthread_t t[THREADS];
    int made = 0;

    s_bumped = 0;
    if (pthread_mutex_init(&s_bump_lock, NULL) != 0) {
        printf("threaded: pthread_mutex_init failed\n");
        return 1;
    }

    for (int i = 0; i < THREADS; i++) {
        const int rc = pthread_create(&t[i], NULL, bump_counter, (void *)(intptr_t)n);
        if (rc != 0) {
            printf("threaded: pthread_create failed (%d)\n", rc);
            break;
        }
        made++;
    }

    for (int i = 0; i < made; i++) {
        pthread_join(t[i], NULL);
    }
    pthread_mutex_destroy(&s_bump_lock);

    printf("counter %d after %d thread(s) x %d\n", s_bumped, made, n);
    const bool own = pthread_equal(pthread_self(), pthread_self()) && !pthread_equal(pthread_self(), s_bumper);
    printf("the main thread is %s\n", own ? "its own" : "not itself, or another");
    return (made == THREADS && s_bumped == THREADS * n && own) ? 0 : 1;
}

static volatile bool s_hogging;

static void *hog_core(void *arg)
{
    while (s_hogging) {
    }
    return arg;
}

/* Two threads that only compute, and the main one waking every few ms: the longest it was kept waiting. */
static int cmd_shared(void)
{
    pthread_t t[2];
    long worst = 0;
    s_hogging = true;
    for (int i = 0; i < 2; i++) {
        if (pthread_create(&t[i], NULL, hog_core, NULL) != 0) {
            printf("shared: pthread_create failed\n");
            return 1;
        }
    }
    for (int i = 0; i < 100; i++) {
        struct timespec a, b;
        const struct timespec ms20 = { .tv_nsec = 20000000 };
        clock_gettime(CLOCK_MONOTONIC, &a);
        nanosleep(&ms20, NULL);
        clock_gettime(CLOCK_MONOTONIC, &b);
        const long late = (long)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 - 20;
        worst = (late > worst) ? late : worst;
    }
    s_hogging = false;
    for (int i = 0; i < 2; i++) {
        pthread_join(t[i], NULL);
    }
    printf("shared: the main thread was never %s (%ld ms at most)\n", (worst < 100) ? "kept waiting" : "served in time", worst);
    return worst >= 100;
}

static void *outlive_main(void *arg)
{
    usleep(300000);
    printf("still here after main\n");
    fflush(stdout);
    return arg;
}

/* The main thread leaves with pthread_exit(): the process is its last thread's to end, with 0. */
static int cmd_mainexit(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, outlive_main, NULL) != 0) {
        printf("mainexit: pthread_create failed\n");
        return 1;
    }
    pthread_exit(NULL);
}

/*
 * Measure the descriptor table, then leave a fraction of it held.
 *
 * Two runs of this answer the only question that matters: does a process that
 * ends holding files give them back? The first reports the table's free
 * capacity and exits holding some of it; the second reports the capacity
 * again, and equal means they came back.
 *
 * The first batch is closed before the fraction is taken, and the fraction is
 * capped at half the capacity, so the table is never full -- a full table
 * cannot load the next app's binary, so a probe that simply fills it takes the
 * board down instead of failing a check.
 */
static int cmd_fdprobe(const char *path, const char *hold_s)
{
    enum { MAX_FDS = 256 };
    static int fds[MAX_FDS];
    int cap = 0;

    while (cap < MAX_FDS) {
        const int fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0) {
            break;
        }
        fds[cap++] = fd;
    }

    printf("capacity %d\n", cap);

    for (int i = 0; i < cap; i++) {
        close(fds[i]);
    }

    int hold = (int)strtol(hold_s, NULL, 10);
    if (hold > cap / 2) {
        hold = cap / 2;
    }

    int held = 0;
    for (int i = 0; i < hold; i++) {
        if (open(path, O_WRONLY | O_CREAT, 0644) < 0) {
            break;
        }
        held++;
    }

    printf("held %d of %d\n", held, hold);
    fflush(stdout);
    return 0;
}

/*
 * dup(2), dup2(2) and fcntl(F_DUPFD).
 *
 * The properties POSIX gives a duplicate, and the only ones worth asserting:
 * the two descriptors share the file offset, closing one does not close the
 * file, and the file goes away when the last does. So this writes, duplicates,
 * closes the original, and reads the bytes back through the duplicate -- which
 * fails with EBADF if that close reached the file.
 *
 * dup2 has to land on the number asked for, and F_DUPFD on the lowest number at
 * or above its argument. Finally everything is closed and the same number is
 * reopened, which fails if a descriptor leaked out of the fixed pool.
 */
/*
 * stdin as a terminal: isatty, its termios and size, and a poll that waits for
 * a key rather than reporting one that is not there. Raw mode is set and put
 * back, and what tcgetattr reads after says whether the set reached the tty.
 */
static int cmd_tty(void)
{
    struct termios t, raw, seen;
    const int got = tcgetattr(0, &t);
    struct winsize ws = { 0 };
    const int sz = ioctl(0, TIOCGWINSZ, &ws);
    printf("tty: isatty %d %d, termios %s, canon %d echo %d, size %s %ux%u\n", isatty(0), isatty(1),
           got == 0 ? "ok" : "none", got == 0 && (t.c_lflag & ICANON) != 0, got == 0 && (t.c_lflag & ECHO) != 0,
           sz == 0 ? "ok" : "none", ws.ws_col, ws.ws_row);
    if (got == 0) {
        raw = t;
        cfmakeraw(&raw);
        tcsetattr(0, TCSANOW, &raw);
        tcgetattr(0, &seen);
        tcsetattr(0, TCSANOW, &t);
        printf("tty: raw reached it %d\n", (seen.c_lflag & (ICANON | ECHO)) == 0);
    }
    fflush(stdout);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    struct pollfd p = { .fd = 0, .events = POLLIN };
    const int r = poll(&p, 1, 300);
    gettimeofday(&t1, NULL);
    const long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000;
    printf("tty: poll %d after %s\n", r, ms >= 250 ? "the timeout" : "less");

    /* The terminal itself, wherever the standard descriptors lead. */
    const int fd = open("/dev/tty", O_RDWR);
    if (fd < 0) {
        printf("tty: /dev/tty errno %d\n", errno);
        return 0;
    }
    static const char say[] = "said to /dev/tty\n";
    const int put = (int)write(fd, say, sizeof(say) - 1);
    p = (struct pollfd){ .fd = fd, .events = POLLOUT };
    printf("tty: /dev/tty isatty %d, rdwr %d, wrote %d, writable %d\n", isatty(fd),
           (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR, put == (int)sizeof(say) - 1, poll(&p, 1, 0) == 1);
    close(fd);
    fflush(stdout);
    int st = 0;
    const pid_t child = vfork();
    if (child == 0) {
        setsid();
        _exit(open("/dev/tty", O_RDWR) < 0 ? errno : 0);
    }
    printf("tty: after setsid errno %d\n", (waitpid(child, &st, 0) == child && WIFEXITED(st)) ? WEXITSTATUS(st) : -1);
    return 0;
}

/*
 * A key's bytes, sent in one write, as a terminal app reads them: one read takes the first, and
 * a poll must then see the rest at once (ncurses parses an escape sequence that way), not wait.
 * `app` asks the terminal for its keypad-mode keys first (DECCKM), as ncurses' keypad() does;
 * a path also gets the result, for a terminal no test can read back.
 */
static int cmd_keyburst(int argc, char **argv)
{
    bool app = false;
    const char *out = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "app") == 0) {
            app = true;
        } else {
            out = argv[i];
        }
    }
    struct termios t, raw;
    if (tcgetattr(0, &t) != 0) {
        printf("keyburst: not a terminal\n");
        return 1;
    }
    raw = t;
    cfmakeraw(&raw);
    tcsetattr(0, TCSANOW, &raw);
    printf("%skeyburst: ready\r\n", app ? "\x1b[?1h" : "");
    fflush(stdout);
    unsigned char first = 0, rest[16];
    const ssize_t n1 = read(0, &first, 1);
    struct pollfd p = { .fd = 0, .events = POLLIN };
    const int ready = poll(&p, 1, 300);
    ssize_t n2 = 0;
    if (ready > 0) {
        n2 = read(0, rest, sizeof(rest));
    }
    tcsetattr(0, TCSANOW, &t);
    char line[128];
    int len = snprintf(line, sizeof(line), "keyburst: first %zd %02x, then poll %d, rest", n1, first, ready);
    for (ssize_t i = 0; i < n2 && len < (int)sizeof(line) - 4; i++) {
        len += snprintf(line + len, sizeof(line) - (size_t)len, " %02x", rest[i]);
    }
    printf("%s%s\n", app ? "\x1b[?1l" : "", line);
    FILE *const f = (out != NULL) ? fopen(out, "w") : NULL;
    if (f != NULL) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
    return 0;
}

/* capget() of a pid (0, the caller) as htop makes it, a version it refuses, and getgroups(). */
static int cmd_caps(int argc, char **argv)
{
    const int pid = (argc > 0) ? atoi(argv[0]) : 0;
    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, pid };
    struct __user_cap_data_struct d[2] = { { 0 } };
    errno = 0;
    const long r = syscall(SYS_capget, &h, d);
    printf("caps: pid %d rc %ld errno %d permitted %08x%08x effective %08x%08x inheritable %08x%08x\n", pid, r, errno,
           (unsigned)d[1].permitted, (unsigned)d[0].permitted, (unsigned)d[1].effective,
           (unsigned)d[0].effective, (unsigned)d[1].inheritable, (unsigned)d[0].inheritable);
    struct __user_cap_header_struct bad = { 0x12345678, 0 };
    errno = 0;
    const long rb = syscall(SYS_capget, &bad, NULL);
    printf("caps: bad version rc %ld errno %d version %08x\n", rb, errno, (unsigned)bad.version);
    gid_t g[32];
    const int n = getgroups(32, g);
    printf("caps: groups %d (count %d):", n, getgroups(0, NULL));
    for (int i = 0; i < n; i++) {
        printf(" %d", (int)g[i]);
    }
    printf("\n");
    return 0;
}

enum { SETID_GROUPS = 32 };

static const char *s_setid_path;
static int          s_setid_uid, s_setid_errno;

/* A thread's view of the credentials: its uid, and whether it may open the path. */
static void *setid_thread(void *arg)
{
    (void)arg;
    s_setid_uid = (int)getuid();
    const int fd = open(s_setid_path, O_RDONLY);
    s_setid_errno = (fd < 0) ? errno : 0;
    if (fd >= 0) {
        close(fd);
    }
    return NULL;
}

static void setid_report(const char *what, int rc)
{
    printf("setid: %s rc %d errno %d\n", what, rc, (rc < 0) ? errno : 0);
}

static void setid_access(const char *self)
{
    errno = 0;
    const int fd = open(s_setid_path, O_RDONLY);
    printf("setid: open errno %d\n", (fd < 0) ? errno : 0);
    if (fd >= 0) {
        close(fd);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, setid_thread, NULL) == 0) {
        pthread_join(t, NULL);
        printf("setid: thread uid %d open errno %d\n", s_setid_uid, s_setid_errno);
    }
    char *const av[] = { (char *)self, "id", NULL };
    pid_t pid;
    fflush(stdout);
    if (posix_spawn(&pid, self, NULL, NULL, av, NULL) == 0) {
        int st;
        waitpid(pid, &st, 0);
    }
}

/*
 * setuid, setgid, setgroups and initgroups by Linux's rules. With a user, the caller is root and
 * becomes that user; without, it tries to become root. Either way the path is one only root reads.
 */
static int cmd_setid(const char *self, const char *path, const char *user)
{
    s_setid_path = path;
    if (user == NULL) {
        setid_report("setuid(0)", setuid(0));
        setid_report("setuid(self)", setuid(getuid()));
        setid_report("setgid(0)", setgid(0));
        setid_report("setgid(self)", setgid(getgid()));
        const gid_t none[1] = { 0 };
        setid_report("setgroups", setgroups(0, none));
        setid_access(self);
        return 0;
    }
    const struct passwd *pw = getpwnam(user);
    if (pw == NULL) {
        printf("setid: no user %s\n", user);
        return 1;
    }
    const uid_t uid = pw->pw_uid;
    const gid_t gid = pw->pw_gid;
    const int max = (int)sysconf(_SC_NGROUPS_MAX);
    printf("setid: NGROUPS_MAX %d\n", max);
    gid_t many[SETID_GROUPS] = { 0 };
    setid_report("setgroups(too many)", setgroups(max + 1, many));
    setid_report("setgroups(65535)", setgroups(1, (const gid_t[]){ 65535 }));
    setid_report("setuid(65535)", setuid(65535));
    gid_t list[SETID_GROUPS];
    int n = SETID_GROUPS;
    printf("setid: getgrouplist %d (%d)\n", getgrouplist(user, gid, list, &n), n);
    int small = 0;
    printf("setid: getgrouplist, no room %d (%d)\n", getgrouplist(user, gid, list, &small), small);
    setid_report("initgroups", initgroups(user, gid));
    n = getgroups(SETID_GROUPS, list);
    printf("setid: groups %d:", n);
    for (int i = 0; i < n; i++) {
        printf(" %d", (int)list[i]);
    }
    printf("\n");
    setid_report("setgid", setgid(gid));
    setid_report("setuid", setuid(uid));
    printf("setid: now uid %d euid %d gid %d egid %d\n", (int)getuid(), (int)geteuid(), (int)getgid(),
           (int)getegid());
    setid_report("setuid(0) after", setuid(0));
    setid_report("setgroups after", setgroups(0, list));
    setid_access(self);
    return 0;
}

/* A child that outlives this process and its session, for init to adopt and reap; it ends with 7. */
static int cmd_orphan(const char *self, const char *secs, const char *mode)
{
    const bool keep = strcmp(mode, "keep") == 0;        /* the child stays in this session */
    if (strcmp(mode, "child") == 0 || strcmp(mode, "kept") == 0) {
        if (mode[0] == 'c') {
            setsid();
        }
        sleep((unsigned)strtol(secs, NULL, 10));
        return 7;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    for (int fd = 0; fd < 3; fd++) {
        posix_spawn_file_actions_addclose(&fa, fd);
    }
    char *const av[] = { (char *)self, "orphan", (char *)secs, keep ? "kept" : "child", NULL };
    pid_t pid;
    const int r = posix_spawn(&pid, self, &fa, NULL, av, NULL);
    posix_spawn_file_actions_destroy(&fa);
    if (r != 0) {
        printf("orphan: spawn failed (%d)\n", r);
        return 1;
    }
    /* Out of this session before it ends, or its hangup takes the child too. */
    for (int i = 0; i < 50 && !keep && getsid(pid) != pid; i++) {
        usleep(100 * 1000);
    }
    printf("orphan: child %d, own session %d\n", (int)pid, getsid(pid) == pid);
    return 0;
}

/* The *at calls, /proc's links and the machine, as a process viewer uses them. */
static int cmd_at(void)
{
    const int dir = open("/proc", O_RDONLY | O_DIRECTORY);
    const int fd = (dir >= 0) ? openat(dir, "self/stat", O_RDONLY) : -1;
    char stat[64] = "";
    if (fd >= 0) {
        const ssize_t n = read(fd, stat, sizeof(stat) - 1);
        stat[n > 0 ? n : 0] = '\0';
        close(fd);
    }
    printf("at: self/stat pid %d, mine %d\n", atoi(stat), (int)getpid());
    if (dir >= 0) {
        close(dir);
    }
    char exe[128] = "";
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    exe[n > 0 ? n : 0] = '\0';
    printf("at: exe %s\n", exe);
    char *dot = realpath("/proc/../bin/./", NULL);
    printf("at: realpath %s\n", dot != NULL ? dot : "(none)");
    free(dot);
    struct utsname u;
    if (uname(&u) == 0) {
        printf("at: uname %s %s\n", u.sysname, u.machine);
    }
    printf("at: clk_tck %ld\n", sysconf(_SC_CLK_TCK));
    return 0;
}

/* dup2 onto a number the app did not open: its own table's in U-mode, the system's (and refused) in M-mode. */
static int cmd_dup_onto(const char *path, int target)
{
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("dup: open: errno %d\n", errno);
        return 1;
    }
    errno = 0;
    const int rc = dup2(fd, target);
    printf("dup2 onto %d: rc=%d errno=%d\n", target, rc, (rc < 0) ? errno : 0);
    fflush(stdout);
    close(fd);
    return 0;
}

/* A device's and a /proc file's descriptors duplicate as a file's do: one offset, open until the last close. */
static int cmd_dupdev(void)
{
    const int n = open("/dev/null", O_RDWR);
    errno = 0;
    const int r0 = dup2(n, 0);
    printf("dupdev: /dev/null onto 0 rc=%d errno=%d\n", r0, (r0 < 0) ? errno : 0);
    char c;
    printf("dupdev: stdin reads %d\n", (r0 == 0) ? (int)read(0, &c, 1) : -1);

    char ref[16], x[8], y[8];
    const int f = open("/proc/meminfo", O_RDONLY);
    const bool have = (f >= 0 && read(f, ref, sizeof(ref)) == (ssize_t)sizeof(ref));
    close(f);
    const int a = open("/proc/meminfo", O_RDONLY);
    const int b = dup(a);
    const bool shared = have && b >= 0 && read(a, x, sizeof(x)) == (ssize_t)sizeof(x) &&
                        read(b, y, sizeof(y)) == (ssize_t)sizeof(y) && memcmp(y, ref + 8, sizeof(y)) == 0;
    close(a);
    const bool survives = b >= 0 && lseek(b, 0, SEEK_SET) == 0 && read(b, y, sizeof(y)) == (ssize_t)sizeof(y) &&
                          memcmp(y, ref, sizeof(y)) == 0;
    close(b);
    printf("dupdev: offset shared %d, open after the first close %d\n", shared, survives);

    errno = 0;
    const pid_t pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    int st = -1;
    if (pid > 0) {
        waitpid(pid, &st, 0);
    }
    printf("dupdev: fork holding /dev/null rc=%d errno=%d\n", (pid < 0) ? -1 : 0, (pid < 0) ? errno : 0);
    close(n);
    return 0;
}

static int cmd_dup(const char *path, const char *mode)
{
    /*
     * A mode that exists to be killed with descriptors open: the reaper has
     * to close every IDF entry a dup left on one key, not just the first, or
     * the pool leaks a descriptor per duplicate.
     */
    if (mode != NULL && strcmp(mode, "hold") == 0) {
        const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            printf("dup: open: errno %d\n", errno);
            return 1;
        }
        int made = 0;
        while (made < 3) {
            if (dup(fd) < 0) {
                break;
            }
            made++;
        }
        printf("dupped %d\n", made);
        fflush(stdout);
        return (made == 3) ? 0 : 1;      /* exits holding all four */
    }

    char buf[32];
    int  rc = 0;

    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("dup: open: errno %d\n", errno);
        return 1;
    }

    const char msg[] = "shared-offset";
    if (write(fd, msg, sizeof(msg) - 1) != (ssize_t)(sizeof(msg) - 1)) {
        printf("dup: write: errno %d\n", errno);
        return 1;
    }

    const int d = dup(fd);
    if (d < 0) {
        printf("dup: dup: errno %d\n", errno);
        return 1;
    }

    close(fd);                          /* the file must survive this */

    if (lseek(d, 0, SEEK_SET) != 0) {
        printf("dup: the duplicate did not share the offset\n");
        rc = 1;
    }
    const ssize_t n = read(d, buf, sizeof(buf));
    if (n != (ssize_t)(sizeof(msg) - 1) ||
        memcmp(buf, msg, sizeof(msg) - 1) != 0) {
        printf("dup: the file did not survive the original close\n");
        rc = 1;
    }

    /* POSIX: land on exactly the number asked, here one above d the app holds (M-mode's table is the system's). */
    const int want = fcntl(d, F_DUPFD, d + 1);
    const int d2 = dup2(d, want);
    close(d);
    if (want < 0 || d2 != want) {
        printf("dup2: returned %d, not %d\n", d2, want);
        rc = 1;
    } else {
        (void)lseek(d2, 0, SEEK_SET);
        if (read(d2, buf, sizeof(buf)) < 0) {
            printf("dup2: the file did not survive the source close\n");
            rc = 1;
        }
        close(d2);
    }

    const int f = open(path, O_RDONLY);
    if (f < 0) {
        printf("dup: reopen: errno %d\n", errno);
        return 1;
    }
    const int fd2 = fcntl(f, F_DUPFD, 8);
    close(f);
    if (fd2 < 8) {
        printf("F_DUPFD: returned %d, below the floor 8\n", fd2);
        rc = 1;
    } else {
        close(fd2);
    }

    const int again = open(path, O_RDONLY);
    if (again != fd) {
        printf("leak: reopened as %d, first open was %d\n", again, fd);
        rc = 1;
    }
    close(again);

    if (rc == 0) {
        printf("dup ok: %d %d %d %d\n", fd, d, d2, fd2);
    }
    fflush(stdout);
    return rc;
}

/* ------------------------------------------------------------------ faults */

static jmp_buf s_fault_jb;

static void on_segv(int sig)
{
    longjmp(s_fault_jb, sig);
}

static void *fault_thread(void *arg)
{
    (void)arg;
    *(volatile int *)0 = 1;
    return NULL;
}

/* A fault of each kind: the app ends with 128 + its signal, and the board keeps running. */
static int fault(const char *kind)
{
    static uint32_t code[2];
    volatile int zero = 0, seven = 7;   /* both unknown, or 1 / x is folded into compares */
    printf("faulting: %s\n", kind);
    fflush(stdout);
    if (strcmp(kind, "null") == 0) {
        *(volatile int *)0 = 1;
    } else if (strcmp(kind, "read") == 0) {
        printf("read %d\n", *(volatile int *)4);
    } else if (strcmp(kind, "ill") == 0) {
#if defined(__XTENSA__)
        __asm__ volatile ("ill");
#else
        __asm__ volatile ("unimp");
#endif
    } else if (strcmp(kind, "div") == 0) {
        printf("quotient %d\n", seven / zero);
    } else if (strcmp(kind, "exec") == 0) {
        ((void (*)(void))(void *)code)();
    } else if (strcmp(kind, "kernel") == 0) {
        printf("length %d\n", (int)strlen((const char *)(uintptr_t)(8 + zero)));
    } else if (strcmp(kind, "handler") == 0) {
        signal(SIGSEGV, on_segv);
        const int sig = setjmp(s_fault_jb);
        if (sig == 0) {
            *(volatile int *)0 = 1;
        }
        printf("recovered from signal %d\n", sig);
        return 0;
    } else if (strcmp(kind, "thread") == 0) {
        pthread_t th;
        pthread_create(&th, NULL, fault_thread, NULL);
        pthread_join(th, NULL);
        for (;;) {
            sleep(1);
        }
    }
    printf("no fault\n");
    return 1;
}

#include <sys/mman.h>

static int mmap_fail(const char *what)
{
    printf("mmap: %s (%s)\n", what, errno_name(errno));
    return 1;
}

/* The mmap contract both builds keep; what an app without an MMU sees differently is checked under its own name. */
static int cmd_mmap(const char *dir)
{
    enum { PG = 4096, FLEN = 6000, ALEN = 10000 };
    char *a = mmap(NULL, ALEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) {
        return mmap_fail("anonymous map");
    }
    for (int i = 0; i < ALEN; i++) {
        if (a[i] != 0) {
            return mmap_fail("anonymous map not zero");
        }
    }
    memset(a, 0x5a, ALEN);
    if (mprotect(a, ALEN, PROT_READ) != 0 || mprotect(a, ALEN, PROT_READ | PROT_WRITE) != 0) {
        return mmap_fail("mprotect");
    }
    if (msync(a, 3 * PG, MS_SYNC) != 0) {
        return mmap_fail("msync over the last page's end");
    }
    if (madvise(a + PG, PG, MADV_DONTNEED) != 0 || a[PG] != 0 || a[2 * PG - 1] != 0 || a[0] != 0x5a ||
        a[2 * PG] != 0x5a) {
        return mmap_fail("MADV_DONTNEED zeroes its pages only");
    }
#if ESPIX_NOMMU_APP
    errno = 0;
    if (munmap(a + PG, PG) == 0 || errno != EINVAL) {
        return mmap_fail("part of a block unmapped");
    }
    unsigned char vec[3];
    if (mincore(a, ALEN, vec) != 0 || vec[0] != 1 || vec[2] != 1) {
        return mmap_fail("mincore");
    }
    errno = 0;
    if (mmap(a, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED || errno != EINVAL) {
        return mmap_fail("MAP_FIXED taken");
    }
    if (munmap(a, 3 * PG) != 0) {
        return mmap_fail("munmap by pages");
    }
#else
    if (munmap(a, ALEN) != 0) {
        return mmap_fail("munmap");
    }
#endif
    errno = 0;
    if (mprotect(a, PG, PROT_READ) == 0 || errno != ENOMEM) {
        return mmap_fail("mprotect took an unmapped range");
    }

    char path[96], buf[FLEN], back[16];
    snprintf(path, sizeof(path), "%s/testapp-mmap-%d", dir, (int)getpid());
    for (int i = 0; i < FLEN; i++) {
        buf[i] = (char)('a' + i % 26);
    }
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, buf, FLEN) != FLEN) {
        return mmap_fail("file");
    }
    char *pv = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, PG);
    if (pv == MAP_FAILED) {
        return mmap_fail("private file map");
    }
    if (memcmp(pv, buf + PG, FLEN - PG) != 0 || pv[FLEN - PG] != 0 || pv[PG - 1] != 0) {
        return mmap_fail("private map is not the file's bytes at the offset, zero past its end");
    }
    char *sh = mmap(NULL, FLEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) {
        return mmap_fail("shared file map");
    }
    pv[0] = 'P';
    sh[1] = 'S';
    if (msync(sh, FLEN, MS_SYNC) != 0 || pread(fd, back, 2, PG) != 2 || back[0] != buf[PG] ||
        pread(fd, back, 2, 0) != 2 || back[1] != 'S') {
        return mmap_fail("msync wrote the shared map back, and only it");
    }
    sh[FLEN - 1] = 'E';
    if (munmap(sh, FLEN) != 0 || pread(fd, back, 1, FLEN - 1) != 1 || back[0] != 'E') {
        return mmap_fail("munmap wrote the shared map back");
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size != FLEN) {
        return mmap_fail("the file's size changed");
    }
    if (munmap(pv, PG) != 0) {
        return mmap_fail("munmap of the private map");
    }
    close(fd);
    unlink(path);
    printf("mmap ok\n");
    return 0;
}

static void on_usr1(int sig)
{
    (void)sig;
}

/* exec in place: the process, its plain descriptors and ignored signals stay; the rest is the new program's. */
static int cmd_exec(const char *self, const char *dir)
{
    errno = 0;
    if (execl("/nonexistent/prog", "prog", (char *)NULL) != -1 || errno != ENOENT) {
        printf("exec: a missing program did not fail with ENOENT (%s)\n", errno_name(errno));
        return 1;
    }
    char path[96], pid[12], a[12], b[12];
    snprintf(path, sizeof(path), "%s/testapp-exec-%d", dir, (int)getpid());
    const int keep = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    const int shut = open(path, O_RDONLY | O_CLOEXEC);
    unlink(path);
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    snprintf(a, sizeof(a), "%d", keep);
    snprintf(b, sizeof(b), "%d", shut);
    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, SIG_IGN);
    setenv("TESTAPP_EXEC", "passed", 1);
    printf("exec: pid %s\n", pid);
    fflush(stdout);
    execl(self, self, "execd", pid, a, b, (char *)NULL);
    printf("exec: failed (%s)\n", errno_name(errno));
    return 1;
}

static int cmd_execd(char **argv)
{
    struct sigaction u1, u2;
    sigaction(SIGUSR1, NULL, &u1);
    sigaction(SIGUSR2, NULL, &u2);
    const char *env = getenv("TESTAPP_EXEC");
    printf("execd: pid %s, kept %s, cloexec %s, handler %s, ignored %s, env %s\n",
           atoi(argv[2]) == (int)getpid() ? "same" : "new", fcntl(atoi(argv[3]), F_GETFD) >= 0 ? "open" : "closed",
           fcntl(atoi(argv[4]), F_GETFD) < 0 ? "closed" : "open", u1.sa_handler == SIG_DFL ? "default" : "kept",
           u2.sa_handler == SIG_IGN ? "kept" : "default", env != NULL ? env : "unset");
    return 0;
}

static int vfork_fail(const char *what, int st)
{
    printf("vfork: %s (status 0x%x, %s)\n", what, st, errno_name(errno));
    return 1;
}

/* posix_spawn, system and popen from a second thread: its task is the one a child borrows. */
static void *vfork_thread(void *arg)
{
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "%s exit 4", (const char *)arg);
    const int st = system(cmd);
    return (void *)(intptr_t)((WIFEXITED(st) && WEXITSTATUS(st) == 4) ? 0 : 1);
}

/* vfork: the child is a process of its own on the parent's memory until it execs or exits. */
static int cmd_vfork(const char *self)
{
    extern char **environ;
    volatile pid_t seen = 0;
    const pid_t me = getpid();
    int st = 0;
    pid_t c = vfork();
    if (c == 0) {
        seen = getpid();
        _exit(gettid() == getpid() ? 7 : 8);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7) {
        return vfork_fail("a child's _exit(7)", st);
    }
    if (seen != c || getpid() != me) {
        return vfork_fail("the child's pid is its own, the parent's unchanged", (int)seen);
    }
    c = vfork();
    if (c == 0) {
        execl(self, self, "exit", "3", (char *)NULL);
        _exit(127);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 3) {
        return vfork_fail("a child's exec", st);
    }
    c = vfork();
    if (c == 0) {
        raise(SIGKILL);
        _exit(1);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
        return vfork_fail("a child that kills itself ends by SIGKILL", st);
    }
    c = vfork();
    if (c == 0) {
        *(volatile int *)0 = 1;
        _exit(1);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) {
        return vfork_fail("a child's fault ends only it, by SIGSEGV", st);
    }
    c = vfork();
    if (c == 0) {
        _exit(setsid() == getpid() ? 0 : 1);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || st != 0) {
        return vfork_fail("a child's setsid, then its exit", st);
    }
    c = vfork();
    if (c == 0) {
        setsid();
        execl(self, self, "exit", "3", (char *)NULL);
        _exit(127);
    }
    if (c <= 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 3) {
        return vfork_fail("a child's setsid, then its exec", st);
    }
    s_act_count = 0;
    signal(SIGALRM, on_act_count);
    c = vfork();
    if (c == 0) {
        execl(self, self, "hold", "2", "64", (char *)NULL);
        _exit(127);
    }
    alarm(1);
    if (c <= 0 || waitpid(c, &st, 0) != c || s_act_count != 1) {
        return vfork_fail("a wait that a handler interrupts", st);
    }
    signal(SIGALRM, SIG_DFL);
    pid_t p;
    char *const nope[] = { "nope", NULL };
    errno = posix_spawn(&p, "/nonexistent/nope", NULL, NULL, nope, environ);
    if (errno != ENOENT) {
        return vfork_fail("posix_spawn of a missing program", 0);
    }
    char cmd[128], line[64];
    snprintf(cmd, sizeof(cmd), "%s exit 5", self);
    st = system(cmd);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 5) {
        return vfork_fail("system", st);
    }
    snprintf(cmd, sizeof(cmd), "%s argv hello", self);
    FILE *const f = popen(cmd, "r");
    bool got = false;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        got = got || strcmp(line, "argv[2] hello\n") == 0;
    }
    st = (f != NULL) ? pclose(f) : -1;
    if (!got || st != 0) {
        return vfork_fail("popen", st);
    }
    pthread_t th;
    void *r = (void *)1;
    if (pthread_create(&th, NULL, vfork_thread, (void *)self) != 0 || pthread_join(th, &r) != 0 || r != NULL) {
        return vfork_fail("system from a thread", (int)(intptr_t)r);
    }
    printf("vfork ok\n");
    return 0;
}

/* A parent killed, by its child, while the child runs on its memory: the child finishes, and the parent ends. */
static int cmd_vforkhold(const char *secs, const char *marker)
{
    const pid_t c = vfork();
    if (c == 0) {
        kill(getppid(), SIGKILL);
        sleep((unsigned)atoi(secs));
        const int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, "survived\n", 9);
        close(fd);
        _exit(0);
    }
    printf("vforkhold: parent resumed\n");
    return 0;
}

/* The same program n more times over: each exec leaves nothing of the last behind. */
static int cmd_execn(const char *self, int n)
{
    if (n <= 0) {
        printf("execn: done, pid %d\n", (int)getpid());
        return 0;
    }
    char next[12];
    snprintf(next, sizeof(next), "%d", n - 1);
    void *const hold = malloc(16 * 1024);
    memset(hold, 1, 16 * 1024);
    execl(self, self, "execn", next, (char *)NULL);
    printf("execn: failed (%s)\n", errno_name(errno));
    return 1;
}

/* getopt's state is this process's: -s sleeps between options, so another instance parses meanwhile. */
static int cmd_opts(int argc, char **argv)
{
    char seen[64] = "";
    int  n = 0, c;
    while ((c = getopt(argc, argv, "a:b:s:")) != -1) {
        if (c == 's') {
            sleep((unsigned)atoi(optarg));
        } else if (c == '?') {
            return 1;
        } else {
            n += snprintf(seen + n, sizeof(seen) - (size_t)n, "%c=%s ", c, optarg);
        }
    }
    printf("opts: %soptind=%d\n", seen, optind);
    return 0;
}

/* TZ is this process's: another instance's TZ, set while this one sleeps, does not move its clock. */
static int cmd_tz(const char *tz, const char *secs)
{
    setenv("TZ", tz, 1);
    tzset();
    sleep((unsigned)atoi(secs));
    const time_t noon = 12 * 3600;
    struct tm tm;
    localtime_r(&noon, &tm);
    printf("tz %s: %02d:00\n", tz, tm.tm_hour);
    return 0;
}

static void at_second(void)
{
    printf("atexit: second\n");
}

static void at_first(void)
{
    printf("atexit: first\n");
}

/* Sleeps holding libc's own lock (atexit's, getenv's, stdio's set-up), for a kill to end it there. */
#include <sys/lock.h>
extern struct __lock __lock___libc_recursive_mutex;
static int cmd_libclock(void)
{
    __retarget_lock_acquire_recursive(&__lock___libc_recursive_mutex);
    printf("libclock: held\n");
    fflush(stdout);
    sleep(60);
    __retarget_lock_release_recursive(&__lock___libc_recursive_mutex);
    return 0;
}

/* long double, which has 128 bits on the S31; volatile, so that libc is asked and not the compiler. */
static int cmd_longdouble(void)
{
    volatile long double x = 2.0L, y = 7.5L;
    const long double    r = sqrtl(x);

    printf("longdouble: %.6Lf %.15Lg %.15Lg floorl %Lg fmodl %Lg powl %Lg\n", r, sinl(x), tanl(x), floorl(y), fmodl(y, x), powl(y, x));
    printf("longdouble: %.0Lf %.2Lf\n", y * 0.1L, y * -0.001L);
    return 0;
}

/* clock() against the clock it says it is. */
static int cmd_clock(void)
{
    struct timespec a, b;

    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
    const clock_t was = clock();
    for (b = a; (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 300; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b)) {
    }
    const unsigned long ms = (unsigned long)(clock() - was) / (CLOCKS_PER_SEC / 1000);
    printf("clock: %s\n", (ms >= 250 && ms < 400) ? "ok" : "wrong");
    return 0;
}

/* atexit handlers run, last registered first, on exit() and on a return from main. */
static int cmd_atexit(const char *how)
{
    atexit(at_second);
    atexit(at_first);
    printf("atexit: registered\n");
    if (strcmp(how, "exit") == 0) {
        exit(0);
    }
    return 0;
}

static int now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

/* Asleep until a window has an event or it is `at`, on nothing else: an event that wakes no one is a check that fails. */
static void gfx_sleep(espix_gfx_t *const *g, int n, int at)
{
    struct pollfd p[2];
    for (int i = 0; i < n; i++) {
        p[i] = (struct pollfd){ .fd = (g[i] != NULL) ? espix_gfx_event_fd(g[i]) : -1, .events = POLLIN };
    }
    const int left = at - now_ms();
    const struct timespec ts = { left / 1000, (left % 1000) * 1000000L };
    sigset_t term, old;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigprocmask(SIG_BLOCK, &term, &old);
    if (left > 0 && !s_stop) {
        (void)ppoll(p, (nfds_t)n, &ts, &old);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
}

/* Two halves, so a pixel either side of the middle shows what width the app last drew at. */
static void gfx_halves(espix_gfx_t *g)
{
    const espix_gfx_fb_t fb = espix_gfx_lock(g);
    for (int y = 0; y < fb.h; y++) {
        uint16_t *row = fb.pixels + y * fb.stride;
        for (int x = 0; x < fb.w; x++) {
            row[x] = (x < fb.w / 2) ? 0x041F : 0xFD20;
        }
    }
    espix_gfx_present(g);
}

/* Every pixel changes from one frame to the next, in many colours. */
static void gfx_wave(espix_gfx_t *g, espix_gfx_surface_t *s, int t)
{
    const espix_gfx_fb_t fb = espix_gfx_surface_lock(s);
    for (int y = 0; y < fb.h; y++) {
        uint16_t *row = fb.pixels + y * fb.stride;
        for (int x = 0; x < fb.w; x++) {
            row[x] = (uint16_t)((((x + t) & 31) << 11) | (((y + 2 * t) & 63) << 5) | (((x + y) / 2 + t) & 31));
        }
    }
    espix_gfx_surface_unlock(s);
    espix_gfx_present_surface(g, s);
}

/* Two windows from one process, each with its own events; a close button ends one. */
static int gfx_two(int w, int h, int secs)
{
    espix_gfx_t *g[2] = { espix_gfx_open_window("one", w, h, 0), espix_gfx_open_window("two", w, h, 0) };
    bool         dirty[2] = { true, true };
    uint8_t      buttons[2] = { 0, 0 };
    int          open = 0;

    for (int i = 0; i < 2; i++) {
        open += g[i] != NULL;
        printf("gfx: %d %s\n", i + 1, g[i] == NULL ? "none" : espix_gfx_is_window(g[i]) ? "window" : "screen");
    }
    const int end = now_ms() + secs * 1000;
    while (open > 0 && !s_stop && now_ms() - end < 0) {
        for (int i = 0; i < 2; i++) {
            espix_input_event_t ev;
            while (g[i] != NULL && espix_gfx_poll_event(g[i], &ev)) {
                if (ev.kind == ESPIX_INPUT_POINTER) {
                    if (ev.buttons != 0 && buttons[i] == 0) {
                        printf("gfx: %d click %d,%d\n", i + 1, ev.x, ev.y);
                    }
                    buttons[i] = ev.buttons;
                } else if (ev.kind == ESPIX_INPUT_RESIZE) {
                    dirty[i] = true;
                } else if (ev.kind == ESPIX_INPUT_CLOSE) {
                    printf("gfx: %d close\n", i + 1);
                    espix_gfx_close(g[i]);
                    g[i] = NULL;
                    open--;
                }
            }
            if (g[i] != NULL && dirty[i]) {
                gfx_halves(g[i]);
                dirty[i] = false;
            }
        }
        if (open > 0) {
            gfx_sleep(g, 2, end);
        }
    }
    printf("gfx: end with %d open\n", open);
    espix_gfx_close(g[0]);
    espix_gfx_close(g[1]);
    return 0;
}

/* A surface drawn in halves and attached to the window: what the desktop shows with no copy. */
static espix_gfx_surface_t *gfx_attach_halves(espix_gfx_t *g, int w, int h)
{
    espix_gfx_surface_t *s = espix_gfx_surface_new(w, h);
    if (s == NULL) {
        return NULL;
    }
    const espix_gfx_fb_t fb = espix_gfx_surface_lock(s);
    for (int y = 0; y < fb.h; y++) {
        uint16_t *row = fb.pixels + y * fb.stride;
        for (int x = 0; x < fb.w; x++) {
            row[x] = (x < fb.w / 2) ? 0x041F : 0xFD20;
        }
    }
    espix_gfx_surface_unlock(s);
    espix_gfx_attach(g, s, 0, 0, 0, 0);
    printf("gfx: attach %dx%d\n", w, h);
    return s;
}

/*
 * A window that attaches its own surface (espix_gfx_attach), drawing again only when resized. "free"
 * frees it once attached and waits; "close" closes the window and goes on writing into the surface.
 */
static int cmd_gfx_attach(const char *how, int w, int h, int secs)
{
    espix_gfx_t *g = espix_gfx_open_window(NULL, w, h, 0);
    if (g == NULL) {
        printf("gfx: no display\n");
        return 1;
    }
    espix_gfx_surface_t *s = gfx_attach_halves(g, w, h);
    if (s == NULL) {
        printf("gfx: no surface\n");
        espix_gfx_close(g);
        return 1;
    }
    if (strcmp(how, "attach-free") == 0) {
        espix_gfx_surface_free(s);
        printf("gfx: freed\n");
        sleep((unsigned)secs);
        espix_gfx_close(g);
        return 0;
    }
    if (strcmp(how, "attach-close") == 0) {
        espix_gfx_close(g);
        const espix_gfx_fb_t fb = espix_gfx_surface_lock(s);
        for (int i = 0; i < 50; i++) {
            for (int y = 0; y < fb.h; y++) {
                for (int x = 0; x < fb.w; x++) {
                    fb.pixels[y * fb.stride + x] = (uint16_t)(i * 1000 + x);
                }
            }
        }
        espix_gfx_surface_unlock(s);
        espix_gfx_surface_free(s);
        printf("gfx: wrote after close\n");
        return 0;
    }

    const int end = now_ms() + secs * 1000;
    const char *why = "timeout";
    while (why[0] == 't' && !s_stop && now_ms() - end < 0) {
        espix_input_event_t ev;
        while (why[0] == 't' && espix_gfx_poll_event(g, &ev)) {
            if (ev.kind == ESPIX_INPUT_RESIZE) {
                printf("gfx: resize %dx%d\n", ev.x, ev.y);
                espix_gfx_surface_t *const n = gfx_attach_halves(g, ev.x, ev.y);
                if (n != NULL) {
                    espix_gfx_surface_free(s);
                    s = n;
                }
            } else if (ev.kind == ESPIX_INPUT_CLOSE) {
                why = "close";
            }
        }
        if (why[0] == 't') {
            gfx_sleep(&g, 1, end);
        }
    }
    printf("gfx: end by %s\n", s_stop ? "SIGTERM" : why);
    espix_gfx_surface_free(s);
    espix_gfx_close(g);
    return 0;
}

/* A gradient on a surface, scaled to a window that was blue: tests/lib/gfx_scaled.py looks at every pixel of it. */
static int gfx_scaled(int sw, int sh, int dw, int dh, int secs)
{
    espix_gfx_t *g = espix_gfx_open_window(NULL, dw, dh, ESPIX_GFX_FIXED);
    espix_gfx_surface_t *s = (g != NULL) ? espix_gfx_surface_new(sw, sh) : NULL;
    if (s == NULL || sw < 2 || sh < 2) {
        printf("gfx: no surface\n");
        return 1;
    }
    espix_gfx_fb_t fb = espix_gfx_lock(g);
    for (int i = 0; i < fb.stride * fb.h; i++) {
        fb.pixels[i] = 0x1f;
    }
    espix_gfx_present(g);
    fb = espix_gfx_surface_lock(s);
    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            fb.pixels[y * fb.stride + x] = (uint16_t)(((x * 31 / (sw - 1)) << 11) | ((y * 63 / (sh - 1)) << 5));
        }
    }
    espix_gfx_surface_unlock(s);
    espix_gfx_present_surface(g, s);
    sleep(secs);
    espix_gfx_surface_free(s);
    espix_gfx_close(g);
    return 0;
}

/* The screen, animated through a scaled surface, or a window drawn in halves; a line per event. */
static int cmd_gfx(int argc, char **argv)
{
    const char *how = argv[0];
    if (strcmp(how, "scaled") == 0 && argc > 5) {
        return gfx_scaled(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
    }
    if (strncmp(how, "attach", 6) == 0) {
        return (argc >= 3) ? cmd_gfx_attach(how, atoi(argv[1]), atoi(argv[2]), (argc > 3) ? atoi(argv[3]) : 60) : 2;
    }
    if (strcmp(how, "blank") == 0 && argc > 3) {    /* a video mode, and nothing drawn in it */
        espix_gfx_t *const g = espix_gfx_open_mode(atoi(argv[1]), atoi(argv[2]));
        if (g == NULL) {
            return 1;
        }
        sleep((unsigned)atoi(argv[3]));
        espix_gfx_close(g);
        return 0;
    }
    const bool hinted = strcmp(how, "hinted") == 0;
    const bool win    = strcmp(how, "window") == 0 || strcmp(how, "fixed") == 0 || hinted;
    const bool mode = strcmp(how, "mode") == 0;
    const bool two  = strcmp(how, "two") == 0;
    if (!win && !mode && !two && strcmp(how, "screen") != 0) {
        return 2;
    }
    int i = 1, w = 0, h = 0;
    if (win || mode || two) {
        if (argc < 3) {
            return 2;
        }
        w = atoi(argv[1]);
        h = atoi(argv[2]);
        i = 3;
    }
    const int secs = (argc > i) ? atoi(argv[i]) : 60;

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, on_signal);
    if (two) {
        return gfx_two(w, h, secs);
    }
    espix_gfx_t *g = win ? espix_gfx_open_window(NULL, w, h, strcmp(how, "fixed") == 0 ? ESPIX_GFX_FIXED : 0)
                   : mode ? espix_gfx_open_mode(w, h) : espix_gfx_open();
    if (g == NULL) {
        printf("gfx: no display\n");
        return 1;
    }
    espix_gfx_surface_t *s = win ? NULL : espix_gfx_surface_new(160, 120);
    if (!win && s == NULL) {
        printf("gfx: no surface\n");
        espix_gfx_close(g);
        return 1;
    }
    const espix_gfx_fb_t fb = espix_gfx_lock(g);
    espix_gfx_unlock(g);
    printf("gfx: %s %dx%d\n", espix_gfx_is_window(g) ? "window" : "screen", fb.w, fb.h);
    if (hinted) {
        espix_gfx_size_hints(g, w - 100, h - 100, w + 100, h + 100);
    }

    const int end = now_ms() + secs * 1000;
    const char *why = "timeout";
    int frames = 0, taken = 0, last = 0;
    bool dirty = true;
    uint8_t buttons = 0;
    while (why[0] == 't' && !s_stop && now_ms() - end < 0) {
        espix_input_event_t ev;
        while (why[0] == 't' && espix_gfx_poll_event(g, &ev)) {
            switch (ev.kind) {
            case ESPIX_INPUT_KEY:
                printf("gfx: key 0x%x\n", (unsigned)ev.keysym);
                why = (ev.keysym == 'q') ? "q" : why;
                break;
            case ESPIX_INPUT_POINTER:
                if (ev.buttons != 0 && buttons == 0) {
                    printf("gfx: click %d,%d\n", ev.x, ev.y);
                }
                buttons = ev.buttons;
                break;
            case ESPIX_INPUT_RESIZE:
                printf("gfx: resize %dx%d\n", ev.x, ev.y);
                dirty = true;
                break;
            case ESPIX_INPUT_CLOSE:
                why = "close";
                break;
            case ESPIX_INPUT_FRAME:
                taken++;
                break;
            case ESPIX_INPUT_FOCUS:
                printf("gfx: focus %d\n", ev.x);
                break;
            case ESPIX_INPUT_LEAVE:
                printf("gfx: leave\n");
                break;
            default:
                break;
            }
        }
        if (win && dirty) {
            gfx_halves(g);
            frames++;
            dirty = false;
        } else if (!win && now_ms() - last >= 20) {
            gfx_wave(g, s, frames++);
            last = now_ms();
        }
        if (why[0] == 't') {
            gfx_sleep(&g, 1, win ? end : last + 20);
        }
    }
    printf("gfx: end by %s, %d frames, %d taken\n", s_stop ? "SIGTERM" : why, frames, taken);
    espix_gfx_surface_free(s);
    espix_gfx_close(g);
    return 0;
}

/* A full-screen terminal app's way in and out: the alternate screen, colour, one key raw. */
static int cmd_altscreen(void)
{
    struct termios t, raw;
    if (tcgetattr(0, &t) != 0) {
        printf("altscreen: not a terminal\n");
        return 1;
    }
    raw = t;
    cfmakeraw(&raw);
    tcsetattr(0, TCSANOW, &raw);
    printf("\x1b[?1049h\x1b[2J\x1b[H\x1b[33maltscreen: drawn\x1b[0m\r\n");
    fflush(stdout);
    unsigned char k = 0;
    const ssize_t n = read(0, &k, 1);
    tcsetattr(0, TCSANOW, &t);
    printf("\x1b[?1049laltscreen: key %zd %02x\n", n, k);
    return 0;
}

/* A server as one runs: what a client sends comes back, and SIGTERM ends its poll with 0. */
static int cmd_serve(const char *port)
{
    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port        = htons((uint16_t)atoi(port));
    if (lfd < 0 || setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
        bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(lfd, 2) != 0) {
        printf("serve: %s\n", errno_name(errno));
        return 1;
    }
    signal(SIGTERM, on_signal);
    printf("serve: pid %d listening on %s\n", (int)getpid(), port);
    fflush(stdout);
    int served = 0, err = 0;
    while (!s_stop) {
        struct pollfd p = { .fd = lfd, .events = POLLIN };
        if (poll(&p, 1, -1) < 0) {
            err = errno;
            continue;
        }
        const int c = accept(lfd, NULL, NULL);
        if (c < 0) {
            continue;
        }
        char buf[128];
        const ssize_t n = recv(c, buf, sizeof(buf), 0);
        if (n > 0) {
            send(c, buf, (size_t)n, 0);
        }
        close(c);
        served++;
    }
    close(lfd);
    printf("serve: %s after %d, poll %s\n", signame(s_last), served, errno_name(err));
    return 0;
}

/*
 * Write a file until the filesystem refuses, then close it: what a full disk
 * answers to write() and to the close() that flushes the last block. With
 * sync_kb, fsync every that many KB, as a careful writer would.
 */
static int cmd_fill(const char *path, long sync_kb)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("fill open %s\n", errno_name(errno));
        return 1;
    }
    static char buf[4096];
    memset(buf, 0xA5, sizeof(buf));
    long long total = 0;
    size_t since_sync = 0;
    int werr = 0;
    for (;;) {
        const ssize_t n = write(fd, buf, sizeof(buf));
        if (n < 0) {
            werr = errno;
            break;
        }
        total += n;
        since_sync += (size_t)n;
        if (sync_kb > 0 && since_sync >= (size_t)sync_kb * 1024) {
            since_sync = 0;
            if (fsync(fd) != 0) {
                werr = errno;
                break;
            }
        }
    }
    const int crc = close(fd);
    const int cerr = errno;
    printf("fill wrote %lld write %s close %s\n", total, errno_name(werr),
           crc == 0 ? "ok" : errno_name(cerr));
    return 0;
}

/* A new file: open with O_CREAT|O_EXCL, write n bytes, close. Each step's answer. */
static int cmd_create(const char *path, const char *bytes)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        printf("create open %s\n", errno_name(errno));
        return 1;
    }
    const long want = strtol(bytes, NULL, 10);
    static char buf[1024];
    memset(buf, 'x', sizeof(buf));
    long done = 0;
    int werr = 0;
    while (done < want) {
        const long left = want - done;
        const ssize_t n = write(fd, buf, left < (long)sizeof(buf) ? (size_t)left : sizeof(buf));
        if (n < 0) {
            werr = errno;
            break;
        }
        done += n;
    }
    const int crc = close(fd);
    const int cerr = errno;
    printf("create open ok write %ld %s close %s\n", done,
           werr ? errno_name(werr) : "ok", crc == 0 ? "ok" : errno_name(cerr));
    return 0;
}

/*
 * Rewrite a file forever, 16 KB at a time, so a kill lands inside the
 * filesystem often: open, write, close, again. Prints nothing until it fails.
 */
static int cmd_churn(const char *path)
{
    static char buf[4096];
    memset(buf, 0x5A, sizeof(buf));
    for (unsigned round = 0;; round++) {
        const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            printf("churn open %s after %u\n", errno_name(errno), round);
            return 1;
        }
        for (int i = 0; i < 4; i++) {
            if (write(fd, buf, sizeof(buf)) < 0) {
                printf("churn write %s after %u\n", errno_name(errno), round);
                close(fd);
                return 1;
            }
        }
        if (close(fd) != 0) {
            printf("churn close %s after %u\n", errno_name(errno), round);
            return 1;
        }
    }
}

/* Two threads change one word at once in every way there is; what one does the other must not undo. */
#define ATOMIC_TURNS 50000
static uint32_t s_word, s_other;
static uint8_t  s_byte;
static uint64_t s_wide;
static int      s_taken, s_under, s_lost;

static void *atomics_thread(void *arg)
{
    const bool first = arg == NULL;
    for (int i = 0; i < ATOMIC_TURNS; i++) {
        __atomic_fetch_add(&s_word, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&s_wide, 0x100000001ull, __ATOMIC_SEQ_CST);
        __atomic_fetch_xor(&s_byte, first ? 1 : 2, __ATOMIC_SEQ_CST);
        __sync_fetch_and_add(&s_other, 3);
        while (__atomic_test_and_set((char *)&s_taken, __ATOMIC_ACQUIRE)) {
            sched_yield();
        }
        s_under++;
        __atomic_clear((char *)&s_taken, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* One stores, and must find it so whatever the other adds meanwhile. */
static void *atomics_store(void *arg)
{
    for (int i = 0; i < ATOMIC_TURNS; i++) {
        if (arg != NULL) {
            __atomic_fetch_add(&s_word, 1, __ATOMIC_SEQ_CST);
        } else {
            __atomic_store_n(&s_word, 0x1000000, __ATOMIC_SEQ_CST);
            s_lost += __atomic_load_n(&s_word, __ATOMIC_SEQ_CST) < 0x1000000;
            __atomic_store_n(&s_word, 0, __ATOMIC_SEQ_CST);
        }
    }
    return NULL;
}

static int cmd_atomics(void)
{
    void *(*const parts[])(void *) = { atomics_thread, atomics_store };
    for (int p = 0; p < 2; p++) {
        pthread_t t[2];
        for (int i = 0; i < 2; i++) {
            pthread_create(&t[i], NULL, parts[p], (void *)(uintptr_t)i);
        }
        for (int i = 0; i < 2; i++) {
            pthread_join(t[i], NULL);
        }
        if (p == 0) {
            const int n = 2 * ATOMIC_TURNS;
            printf("atomics: %s\n", (s_word == (uint32_t)n && s_wide == n * 0x100000001ull && s_byte == 0 && s_other == 3u * n && s_under == n)
                                       ? "every change counts" : "some were lost");
        }
    }
    printf("atomics: %d stores lost\n", s_lost);
    return s_lost != 0;
}

/*
 * One program started and ended by several threads at once, over and over: each start must run it whole. Another
 * program than this one, so that its shared text has at times no process left.
 */
static const char *s_starts_prog;
static int         s_starts_times, s_starts_bad;

static void *starts_lane(void *arg)
{
    for (int i = 0; i < s_starts_times; i++) {
        char *const av[] = { "testapp", "exit", "3", NULL };
        pid_t pid;
        int   st = 0;
        if (posix_spawn(&pid, s_starts_prog, NULL, NULL, av, environ) != 0 || waitpid(pid, &st, 0) != pid ||
            !WIFEXITED(st) || WEXITSTATUS(st) != 3) {
            printf("starts: round %d ended with %#x\n", i, st);
            __atomic_add_fetch(&s_starts_bad, 1, __ATOMIC_SEQ_CST);
        }
    }
    return arg;
}

static int cmd_starts(const char *prog, int lanes, int times)
{
    pthread_t t[8];
    s_starts_prog = prog;
    s_starts_times = times;
    lanes = (lanes < 1) ? 1 : (lanes > 8) ? 8 : lanes;
    for (int i = 0; i < lanes; i++) {
        pthread_create(&t[i], NULL, starts_lane, NULL);
    }
    for (int i = 0; i < lanes; i++) {
        pthread_join(t[i], NULL);
    }
    printf("starts: %d of %d went wrong\n", s_starts_bad, lanes * times);
    return s_starts_bad != 0;
}

static bool send_to(const char *path, const char *text)
{
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    strncpy(to.sun_path, path, sizeof(to.sun_path) - 1);
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const bool ok = fd >= 0 && sendto(fd, text, strlen(text), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)strlen(text);
    if (!ok) {
        printf("%s: %s\n", path, errno_name(errno));
    }
    close(fd);
    return ok;
}

/* A Type=notify service: up after a while, or as `child` says so, or never. */
static int cmd_notify(const char *self, const char *how)
{
    const char *const to = getenv("NOTIFY_SOCKET");
    if (to == NULL) {
        printf("no NOTIFY_SOCKET\n");
        return 1;
    }
    if (strcmp(how, "now") == 0) {
        return !send_to(to, "READY=1");
    }
    (void)send_to(to, "STATUS=warming up");
    sleep(1);
    if (strcmp(how, "child") == 0) {
        char *av[] = { (char *)self, "notify", "now", NULL };
        extern char **environ;
        pid_t pid;
        int   st;
        if (posix_spawn(&pid, self, NULL, NULL, av, environ) == 0) {
            waitpid(pid, &st, 0);
        }
    } else if (strcmp(how, "never") != 0) {
        (void)send_to(to, "READY=1\nSTATUS=serving");
    }
    if (strcmp(how, "exit") != 0) {
        sleep(60);
    }
    return 0;
}

/* What /dev/log makes of what is sent to it. */
static int cmd_devlog(void)
{
    openlog("devlog", LOG_PID, LOG_DAEMON);
    syslog(LOG_WARNING, "by syslog(), %d and %s", 42, "text");
    closelog();
    return !(send_to("/dev/log", "<27>Dec 26 10:20:30 stamped[7]: an error") && send_to("/dev/log", "bare text") &&
             send_to("/dev/log", "<30>two: line one\nline two\n") && send_to("/dev/log", "") && send_to("/dev/log", "<"));
}

static void usage(void)
{
    printf("usage: testapp <command> [args]\n"
           "  exit <n>            return from main with status n\n"
           "  exitcall <n>        call exit(n) -- the library path, not a return\n"
           "  _Exit <n>           call _Exit(n)\n"
           "  abort               call abort(); ends the app, not the board\n"
           "  fault <kind>        null | read | ill | div | exec | kernel | handler | thread\n"
           "  assert              fail an assertion, which reaches __assert_func\n"
           "  argv [args...]      echo argc and each argument\n"
           "  probe <path>...     open each path, report ok or errno\n"
           "  stat <path>         stat and fstat, with the app own uid\n"
           "  id                  uid, gid, euid and egid as the ABI answers them\n"
           "  setid <path> [user] setuid and friends; with a user, as root, become them\n"
           "  orphan <secs>       leave a child that ends with 7 after secs, for init to reap\n"
           "  dupdev              dup and dup2 of /dev/null and a /proc file\n"
           "  chmod <path> <oct>  chmod, report ok or errno\n"
           "  cd <path>           chdir then getcwd\n"
           "  write <path> <text> create and write\n"
           "  read <path>         read the first line back\n"
           "  hexdump <path> <off> <len>\n"
           "                      hex and ascii at an offset, for superblocks\n"
           "  out <n> [width]     print n lines, each padded to width bytes\n"
           "  outbuf <n>          the same lines, 4KB-buffered (few packets)\n"
           "  both                one line to stdout, one to stderr\n"
           "  cat                 echo stdin, then its byte count\n"
           "  sink                read stdin, report the byte count only\n"
           "  sig [mode]          handlers (default) | ignore | spin | alarm | size | winch | pipe | select\n"
           "                      | mutex | threadsleep | group | thread (S31)\n"
           "  ids                 pid, parent, process group and session\n"
           "  sleep <secs>        sleep, for signal and job-control tests\n"
           "  hold <secs> <bytes>...  hold memory, sleeping secs, then release\n"
           "  holdthread <bytes>  free, in a new thread, what main allocated\n"
           "  leak <bytes>...     allocate and return without freeing any of it\n"
           "  leakthread <bytes> allocate in a new thread, never free it\n"
           "  threaded <n>        four threads add n each under a mutex\n"
           "  fdprobe <path> <hold>  report fd capacity, then hold some\n"
           "  dup <path> [hold]   dup/dup2/fcntl(F_DUPFD); hold exits holding them\n"
           "  dup <path> onto <n> dup2 onto a number the app did not open\n"
           "  env get <NAME>      print a variable as the app sees it\n"
           "  env set <N=V>       setenv in this process, then read it back\n"
           "  env unset <NAME>    unsetenv, then read it back\n"
           "  abi <path>          call the published ABI by name, on a readable file\n"
           "  dl                  the auxv and the objects the kernel loaded (S31)\n"
           "  truncate <path> <n> truncate(2) then ftruncate(2), to n and n/2\n"
           "  fill <path> [kb]    write until the filesystem refuses, then close;\n"
           "                      fsync every kb KB if given\n"
           "  create <path> <n>   O_CREAT|O_EXCL, write n bytes, close: each answer\n"
           "  linuxabi <dir>      raw calls, compared with Linux's literal values\n"
           "  rawsock             open a raw socket, which is root's to do\n"
           "  churn <path>        rewrite a 16 KB file forever, for kill tests\n"
           "  hog                 malloc and free forever, with no other call\n"
           "  draw [spin]         lists of fills, copies and blends, against a model (draw.c)\n"
           "  locks <file>        file locks between two processes (locks.c)\n"
           "  mapped <file>       a file two processes map shared (mapped.c)\n"
           "  links <dir>         symbolic links, in an empty directory (links.c)\n"
           "  hardlinks <dir>     and files with more than one name\n"
           "  fifo <dir>          named pipes, in an empty directory (fifo.c)\n"
           "  procfd <dir>        /proc/<pid>/fd, in an empty directory (procfd.c)\n"
           "  mounts <device> <dir> <type>  mount() and umount(), as root (mounts.c)\n"
           "  ifs                 the interfaces' ioctls, and /proc/net (ifs.c)\n"
           "  tun                 a program as a network interface, as root (tun.c)\n"
           "  netwait             waiting for sockets, and what they hold (netwait.c)\n"
           "  sigs [pid]          queued signals, sigwait(), and another user's pid (sigs.c)\n"
           "  unixsock <dir>      Unix sockets, in an empty directory (unixsock.c)\n"
           "  shm                 files in memory, by name and without one (shm.c)\n"
           "  sync                locks between threads and between processes (sync.c)\n"
           "  atomics             two threads' atomics on one word, against each other\n"
           "  starts <testapp-static> <n> <times>  n threads each start it, times over\n"
           "  devlog              lines of all kinds to /dev/log\n"
           "  notify <how>        a Type=notify service: up in a second (up, exit), by a child, or never\n"
           "  shared              the main thread beside two that only compute\n"
           "  mainexit            the main thread leaves; another prints after it\n"
           "  names <dir> [n] [seed]  n random changes to a few names, stat() checked after each\n"
           "  iov                 readv, writev, sendmsg, recvmsg, statvfs and strsep\n"
           "  mmap <dir>          the mapping calls, as a POSIX app\n"
           "  exec <dir>          exec in place: what stays and what goes\n"
           "  execn <n>           exec itself n more times\n"
           "  vfork               vfork, posix_spawn, system and popen\n"
           "  vforkhold <s> <file>  a vfork's child kills its parent, sleeps, then writes file\n"
           "  opts [-a x] [-s secs] [-b y]  getopt, sleeping at -s; prints what it parsed\n"
           "  tz <TZ> <secs>      set TZ, sleep, print noon UTC in it\n"
           "  atexit exit|return  two atexit handlers, then exit() or a return from main\n"
           "  gfx screen [secs] | gfx mode|window|fixed|hinted|two <w> <h> [secs]\n"
           "  gfx scaled <w> <h> <window w> <window h> <secs>\n"
           "                      draw on the screen or in a window, printing each event;\n"
           "                      hinted limits the window to 100 either way of w x h,\n"
           "                      two opens windows \"one\" and \"two\"\n"
           "  altscreen           the alternate screen, in colour, until a key\n"
           "  serve <port>        send back what each TCP client sends, until SIGTERM\n");
}

int cmd_linuxabi(const char *dir);      /* linuxabi.c */
int cmd_locks(const char *self, const char *file);    /* locks.c */
int cmd_draw(bool spin);                              /* draw.c */
int locks_peer(const char *file);
int cmd_mapped(const char *self, const char *file);   /* mapped.c */
int mapped_peer(const char *file);
int cmd_hardlinks(const char *self, const char *dir);
int cmd_fifo(const char *self, const char *dir);      /* fifo.c */
int fifo_peer(const char *path);
int cmd_procfd(const char *self, const char *dir);    /* procfd.c */
int cmd_ifs(void);     /* ifs.c */
int cmd_tun(void);     /* tun.c */
int cmd_netwait(const char *self, const char *arg);   /* netwait.c */
int cmd_sigs(int stranger);     /* sigs.c */
int cmd_mounts(const char *self, const char *verb, const char *dev, const char *dir, const char *type);    /* mounts.c */
int cmd_links(const char *self, const char *dir);     /* links.c */
int cmd_unixsock(const char *self, const char *dir);  /* unixsock.c */
int cmd_unixpeer(const char *dir);
int cmd_shm(const char *self);                        /* shm.c */
int cmd_sync(const char *self);                       /* sync.c */
int sync_peer(const char *file);
int shm_peer(const char *sock);

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }

    const char *cmd = argv[1];

    if (strcmp(cmd, "exit") == 0 && argc > 2) {
        return (int)strtol(argv[2], NULL, 10);
    }
    /*
     * exit() itself, which is a different path from the return above: the
     * app's libc runs atexit and flushes, then the exit syscall. Each must reach
     * the shell as a status with the device still running.
     *
     * The flush is the test's own, so the line the shell asserts on is there
     * whatever the buffering does -- what is under test is which code path
     * terminates the process, not what is lost on the way out.
     */
    if (strcmp(cmd, "exitcall") == 0 && argc > 2) {
        const int n = (int)strtol(argv[2], NULL, 10);
        printf("calling exit(%d)\n", n);
        fflush(stdout);
        exit(n);
    }
    if (strcmp(cmd, "_Exit") == 0 && argc > 2) {
        const int n = (int)strtol(argv[2], NULL, 10);
        printf("calling _Exit(%d)\n", n);
        fflush(stdout);
        _Exit(n);
    }
    if (strcmp(cmd, "fault") == 0 && argc > 2) {
        return fault(argv[2]);
    }
    if (strcmp(cmd, "names") == 0 && argc > 2) {
        return cmd_names(argv[2], (argc > 3) ? atoi(argv[3]) : 200, (argc > 4) ? atoi(argv[4]) : 1);
    }
    if (strcmp(cmd, "draw") == 0) {
        return cmd_draw(argc > 2);
    }
    if (strcmp(cmd, "locks") == 0 && argc > 2) {
        return cmd_locks(argv[0], argv[2]);
    }
    if (strcmp(cmd, "locks-peer") == 0 && argc > 2) {
        return locks_peer(argv[2]);
    }
    if (strcmp(cmd, "unixsock") == 0 && argc > 2) {
        return cmd_unixsock(argv[0], argv[2]);
    }
    if (strcmp(cmd, "sync") == 0) {
        return cmd_sync(argv[0]);
    }
    if (strcmp(cmd, "sync-peer") == 0 && argc > 2) {
        return sync_peer(argv[2]);
    }
    if (strcmp(cmd, "starts") == 0 && argc > 4) {
        return cmd_starts(argv[2], atoi(argv[3]), atoi(argv[4]));
    }
    if (strcmp(cmd, "atomics") == 0) {
        return cmd_atomics();
    }
    if (strcmp(cmd, "devlog") == 0) {
        return cmd_devlog();
    }
    if (strcmp(cmd, "notify") == 0 && argc > 2) {
        return cmd_notify(argv[0], argv[2]);
    }
    if (strcmp(cmd, "shm") == 0) {
        return cmd_shm(argv[0]);
    }
    if (strcmp(cmd, "shm-peer") == 0 && argc > 2) {
        return shm_peer(argv[2]);
    }
    if (strcmp(cmd, "unixpeer") == 0 && argc > 2) {
        return cmd_unixpeer(argv[2]);
    }
    if (strcmp(cmd, "links") == 0 && argc > 2) {
        return cmd_links(argv[0], argv[2]);
    }
    if (strcmp(cmd, "hardlinks") == 0 && argc > 2) {
        return cmd_hardlinks(argv[0], argv[2]);
    }
    if (strcmp(cmd, "fifo") == 0 && argc > 2) {
        return cmd_fifo(argv[0], argv[2]);
    }
    if (strcmp(cmd, "procfd") == 0 && argc > 2) {
        return cmd_procfd(argv[0], argv[2]);
    }
    if (strcmp(cmd, "netwait") == 0) {
        return cmd_netwait(argv[0], (argc > 2) ? argv[2] : NULL);
    }
    if (strcmp(cmd, "tun") == 0) {
        return cmd_tun();
    }
    if (strcmp(cmd, "ifs") == 0) {
        return cmd_ifs();
    }
    if (strcmp(cmd, "sigs") == 0) {
        return cmd_sigs((argc > 2) ? atoi(argv[2]) : 0);
    }
    if (strncmp(cmd, "mounts", 6) == 0 && argc > 4) {
        return cmd_mounts(argv[0], cmd, argv[2], argv[3], argv[4]);
    }
    if (strcmp(cmd, "fifo-peer") == 0 && argc > 2) {
        return fifo_peer(argv[2]);
    }
    if (strcmp(cmd, "mapped") == 0 && argc > 2) {
        return cmd_mapped(argv[0], argv[2]);
    }
    if (strcmp(cmd, "mapped-peer") == 0 && argc > 2) {
        return mapped_peer(argv[2]);
    }
    if (strcmp(cmd, "shared") == 0) {
        return cmd_shared();
    }
    if (strcmp(cmd, "mainexit") == 0) {
        return cmd_mainexit();
    }
    if (strcmp(cmd, "iov") == 0) {
        return cmd_iov();
    }
    if (strcmp(cmd, "hog") == 0) {
        for (void *volatile p;;) {
            p = malloc(64);
            free(p);
        }
    }
    if (strcmp(cmd, "abort") == 0) {
        printf("calling abort()\n");
        fflush(stdout);
        abort();
    }
    if (strcmp(cmd, "assert") == 0) {
        printf("about to fail an assertion\n");
        fflush(stdout);
        assert(argc < 0);
        printf("assert did not fire\n");
        return 1;
    }
    if (strcmp(cmd, "argv") == 0) {
        printf("argc %d\n", argc);
        for (int i = 0; i < argc; i++) {
            printf("argv[%d] %s\n", i, argv[i]);
        }
        return 0;
    }
    if (strcmp(cmd, "probe") == 0 && argc > 2) {
        return cmd_probe(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "may") == 0 && argc > 2) {
        return cmd_may(argv[2]);
    }
    if (strcmp(cmd, "chmod") == 0 && argc > 3) {
        return cmd_chmod(argv[2], argv[3]);
    }
    if (strcmp(cmd, "id") == 0) {
        return cmd_id();
    }
    if (strcmp(cmd, "stat") == 0 && argc > 2) {
        return cmd_stat(argv[2]);
    }
    if (strcmp(cmd, "cd") == 0 && argc > 2) {
        return cmd_cd(argv[2]);
    }
    if (strcmp(cmd, "write") == 0 && argc > 3) {
        return cmd_write(argv[2], argv[3]);
    }
    if (strcmp(cmd, "read") == 0 && argc > 2) {
        return cmd_read(argv[2]);
    }
    if (strcmp(cmd, "hexdump") == 0 && argc > 4) {
        return cmd_hexdump(argv[2], argv[3], argv[4]);
    }
    if (strcmp(cmd, "outbuf") == 0 && argc > 2) {
        return cmd_outbuf(argv[2]);
    }
    if (strcmp(cmd, "both") == 0) {
        return cmd_both();
    }
    if (strcmp(cmd, "cat") == 0) {
        return cmd_cat();
    }
    if (strcmp(cmd, "sink") == 0) {
        return cmd_sink();
    }
    if (strcmp(cmd, "sig") == 0) {
        return cmd_sig((argc > 2) ? argv[2] : NULL);
    }
    if (strcmp(cmd, "out") == 0 && argc > 2) {
        return cmd_out(argv[2], (argc > 3) ? argv[3] : NULL);
    }
    if (strcmp(cmd, "env") == 0 && argc > 2) {
        return cmd_env(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "ids") == 0) {
        printf("pid=%d ppid=%d pgrp=%d sid=%d\n", (int)getpid(), (int)getppid(),
               (int)getpgrp(), (int)getsid(0));
        return 0;
    }

    if (strcmp(cmd, "sleep") == 0 && argc > 2) {
        sleep((unsigned)strtol(argv[2], NULL, 10));
        printf("slept %s\n", argv[2]);
        return 0;
    }

    if (strcmp(cmd, "hold") == 0 && argc > 3) {
        return cmd_hold(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "holdthread") == 0 && argc > 2) {
        return cmd_holdthread(argv[2]);
    }
    if (strcmp(cmd, "leak") == 0 && argc > 2) {
        return cmd_leak(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "leakthread") == 0 && argc > 2) {
        return cmd_leakthread(argv[2]);
    }
    if (strcmp(cmd, "threaded") == 0 && argc > 2) {
        return cmd_threaded(argv[2]);
    }
    if (strcmp(cmd, "fdprobe") == 0 && argc > 3) {
        return cmd_fdprobe(argv[2], argv[3]);
    }
    if (strcmp(cmd, "tty") == 0) {
        return cmd_tty();
    }
    if (strcmp(cmd, "keyburst") == 0) {
        return cmd_keyburst(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "caps") == 0) {
        return cmd_caps(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "orphan") == 0 && argc > 2) {
        return cmd_orphan(argv[0], argv[2], (argc > 3) ? argv[3] : "");
    }
    if (strcmp(cmd, "setid") == 0 && argc > 2) {
        return cmd_setid(argv[0], argv[2], (argc > 3) ? argv[3] : NULL);
    }
    if (strcmp(cmd, "at") == 0) {
        return cmd_at();
    }
    if (strcmp(cmd, "dup") == 0 && argc > 4 && strcmp(argv[3], "onto") == 0) {
        return cmd_dup_onto(argv[2], atoi(argv[4]));
    }
    if (strcmp(cmd, "dupdev") == 0) {
        return cmd_dupdev();
    }
    if (strcmp(cmd, "dup") == 0 && argc > 2) {
        return cmd_dup(argv[2], (argc > 3) ? argv[3] : NULL);
    }

    if (strcmp(cmd, "mmap") == 0 && argc > 2) {
        return cmd_mmap(argv[2]);
    }
    if (strcmp(cmd, "exec") == 0 && argc > 2) {
        return cmd_exec(argv[0], argv[2]);
    }
    if (strcmp(cmd, "execd") == 0 && argc > 4) {
        return cmd_execd(argv);
    }
    if (strcmp(cmd, "execv") == 0 && argc > 2) {
        execv(argv[2], argv + 2);
        printf("execv: failed (%s)\n", errno_name(errno));
        return 1;
    }
    if (strcmp(cmd, "execn") == 0 && argc > 2) {
        return cmd_execn(argv[0], atoi(argv[2]));
    }
    if (strcmp(cmd, "vfork") == 0) {
        return cmd_vfork(argv[0]);
    }
    if (strcmp(cmd, "vforkhold") == 0 && argc > 3) {
        return cmd_vforkhold(argv[2], argv[3]);
    }
    if (strcmp(cmd, "opts") == 0) {
        return cmd_opts(argc - 1, argv + 1);
    }
    if (strcmp(cmd, "tz") == 0 && argc > 3) {
        return cmd_tz(argv[2], argv[3]);
    }
    if (strcmp(cmd, "atexit") == 0 && argc > 2) {
        return cmd_atexit(argv[2]);
    }
    if (strcmp(cmd, "longdouble") == 0) {
        return cmd_longdouble();
    }
    if (strcmp(cmd, "clock") == 0) {
        return cmd_clock();
    }
    if (strcmp(cmd, "libclock") == 0) {
        return cmd_libclock();
    }
    if (strcmp(cmd, "abi") == 0 && argc > 2) {
        return cmd_abi(argv[2]);
    }
#if ESPIX_UMODE_APP
    if (strcmp(cmd, "dl") == 0) {
        return cmd_dl();
    }
#endif
    if (strcmp(cmd, "truncate") == 0 && argc > 3) {
        return cmd_truncate(argv[2], argv[3]);
    }
    if (strcmp(cmd, "linuxabi") == 0 && argc > 2) {
        return cmd_linuxabi(argv[2]);
    }
    if (strcmp(cmd, "rawsock") == 0) {
        const int fd = socket(AF_INET, SOCK_RAW, 1);
        printf("rawsock: %s\n", (fd >= 0) ? "ok" : errno_name(errno));
        return (fd >= 0) ? 0 : 1;
    }
    if (strcmp(cmd, "openfile") == 0 && argc > 2) {
        return cmd_openfile(argv[2]);
    }
    if (strcmp(cmd, "fill") == 0 && argc > 2) {
        return cmd_fill(argv[2], argc > 3 ? strtol(argv[3], NULL, 10) : 0);
    }
    if (strcmp(cmd, "create") == 0 && argc > 3) {
        return cmd_create(argv[2], argv[3]);
    }
    if (strcmp(cmd, "churn") == 0 && argc > 2) {
        return cmd_churn(argv[2]);
    }
    if (strcmp(cmd, "gfx") == 0 && argc > 2) {
        return cmd_gfx(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "altscreen") == 0) {
        return cmd_altscreen();
    }
    if (strcmp(cmd, "serve") == 0 && argc > 2) {
        return cmd_serve(argv[2]);
    }

    printf("testapp: unknown command '%s'\n", cmd);
    usage();
    return 2;
}
