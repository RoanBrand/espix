/*
 * File locks between two processes: testapp locks <file>. The other process is this program again, told what to
 * do a line at a time. Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -DLOCKS_MAIN -o locks tests/app/locks.c && ./locks /tmp/f
 */
#define _GNU_SOURCE     /* F_OFD_SETLK */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *s_self, *s_file;
static int s_done, s_bad;
static struct {
    pid_t pid;
    int   to, from;
} s_peer;

static void check(const char *what, bool ok)
{
    s_done++;
    if (!ok) {
        s_bad++;
        printf("locks: not as Linux: %s\n", what);
    }
}

/* ------------------------------------------------------------------ */

static const char *why(int r)
{
    return (r >= 0) ? "ok" : (errno == EAGAIN || errno == EACCES) ? "busy" : (errno == EINTR) ? "intr"
           : (errno == EDEADLK) ? "deadlock" : (errno == EBADF) ? "badf" : (errno == EINVAL) ? "inval" : strerror(errno);
}

static int range(int fd, int cmd, int type, int whence, long long start, long long len, struct flock *out)
{
    struct flock l = { .l_type = (short)type, .l_whence = (short)whence, .l_start = start, .l_len = len };
    const int r = fcntl(fd, cmd, &l);
    if (out != NULL) {
        *out = l;
    }
    return r;
}

static int set(int fd, int type, long long start, long long len)
{
    return range(fd, F_SETLK, type, SEEK_SET, start, len, NULL);
}

/* The other process: s and w set and wait for a range, g asks after one, f is flock(), c closes, o opens; r, w or u for a type. */
int locks_peer(const char *file)
{
    char line[80];
    int fd = open(file, O_RDWR);

    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fgets(line, sizeof(line), stdin) != NULL) {
        long long start = 0, len = 0;
        char t = 'u';
        int op = 0;
        struct flock l;
        (void)sscanf(line + 1, " %c %lld %lld", &t, &start, &len);
        (void)sscanf(line + 1, " %d", &op);
        const int type = (t == 'r') ? F_RDLCK : (t == 'w') ? F_WRLCK : F_UNLCK;
        switch (line[0]) {
        case 's': printf("%s\n", why(set(fd, type, start, len))); break;
        case 'w': printf("%s\n", why(range(fd, F_SETLKW, type, SEEK_SET, start, len, NULL))); break;
        case 'g':
            if (range(fd, F_GETLK, type, SEEK_SET, start, len, &l) != 0) {
                printf("%s\n", why(-1));
            } else if (l.l_type == F_UNLCK) {
                printf("free\n");
            } else {
                printf("%c %lld %lld %d\n", (l.l_type == F_RDLCK) ? 'r' : 'w', (long long)l.l_start, (long long)l.l_len, (int)l.l_pid);
            }
            break;
        case 'f': printf("%s\n", why(flock(fd, op))); break;
        case 'c': printf("%s\n", why(close(fd))); break;
        case 'o': printf("%s\n", why(fd = open(file, O_RDWR))); break;
        default: return 0;
        }
        fflush(stdout);
    }
    return 0;
}

/* ------------------------------------------------------------------ */

static bool peer_start(void)
{
    int to[2], from[2];
    char *av[] = { (char *)s_self, (char *)"locks-peer", (char *)s_file, NULL };
    posix_spawn_file_actions_t fa;

    if (pipe(to) != 0 || pipe(from) != 0) {
        return false;
    }
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, to[0], 0);
    posix_spawn_file_actions_adddup2(&fa, from[1], 1);
    posix_spawn_file_actions_addclose(&fa, to[1]);
    posix_spawn_file_actions_addclose(&fa, from[0]);
    const int r = posix_spawn(&s_peer.pid, s_self, &fa, NULL, av, NULL);
    posix_spawn_file_actions_destroy(&fa);
    close(to[0]);
    close(from[1]);
    s_peer.to   = to[1];
    s_peer.from = from[0];
    return r == 0;
}

static int peer_end(int sig)
{
    int st = 0;
    if (sig != 0) {
        kill(s_peer.pid, sig);
    } else {
        (void)!write(s_peer.to, "q\n", 2);
    }
    waitpid(s_peer.pid, &st, 0);
    close(s_peer.to);
    close(s_peer.from);
    return st;
}

static void tell(const char *cmd)
{
    char line[80];
    const int n = snprintf(line, sizeof(line), "%s\n", cmd);
    (void)!write(s_peer.to, line, (size_t)n);
}

/* Its answer, or "" when there is none within ms. */
static const char *answer(int ms)
{
    static char line[80];
    size_t n = 0;
    struct pollfd p = { .fd = s_peer.from, .events = POLLIN };
    while (n < sizeof(line) - 1 && poll(&p, 1, ms) > 0 && read(s_peer.from, &line[n], 1) == 1 && line[n] != '\n') {
        n++;
    }
    line[n] = '\0';
    return line;
}

static bool says(const char *cmd, const char *want)
{
    tell(cmd);
    const char *const got = answer(5000);
    if (strcmp(got, want) != 0) {
        printf("locks: %s: \"%s\", wanted \"%s\"\n", cmd, got, want);
        return false;
    }
    return true;
}

static void on_alarm(int sig)
{
    (void)sig;
}

static void ranges(int fd)
{
    char want[80];

    check("a write lock keeps others' of both kinds off", set(fd, F_WRLCK, 0, 100) == 0 && says("s w 50 1", "busy") && says("s r 99 1", "busy"));
    check("and no byte more", says("s w 100 10", "ok") && says("s u 100 10", "ok"));
    snprintf(want, sizeof(want), "w 0 100 %d", (int)getpid());
    check("F_GETLK tells whose it is", says("g r 10 5", want) && says("g w 100 1", "free"));
    check("a hole unlocked in the middle", set(fd, F_UNLCK, 40, 10) == 0 && says("s w 40 10", "ok") && says("s w 39 1", "busy") && says("s w 50 1", "busy"));
    check("is refused back while another has it", set(fd, F_WRLCK, 45, 1) < 0 && (errno == EAGAIN || errno == EACCES) && says("s u 0 0", "ok"));
    snprintf(want, sizeof(want), "w 0 100 %d", (int)getpid());
    check("and filled in, is one lock again", set(fd, F_WRLCK, 40, 10) == 0 && says("g w 0 0", want));
    check("the middle made a read lock", set(fd, F_RDLCK, 20, 20) == 0 && says("s r 20 20", "ok") && says("s w 20 1", "busy") && says("s r 19 1", "busy") &&
                                         says("s r 40 1", "busy") && says("s u 0 0", "ok"));
    check("readers share, and a writer waits for them all", set(fd, F_UNLCK, 0, 0) == 0 && set(fd, F_RDLCK, 0, 10) == 0 && says("s r 0 10", "ok") &&
                                                            set(fd, F_WRLCK, 0, 10) < 0 && says("s u 0 0", "ok") && set(fd, F_WRLCK, 0, 10) == 0);
    check("length 0 is to the end, past 4 GB too", set(fd, F_UNLCK, 0, 0) == 0 && set(fd, F_WRLCK, 100, 0) == 0 && says("s w 5000000000 1", "busy") && says("s w 0 100", "ok"));
    snprintf(want, sizeof(want), "w 100 0 %d", (int)getpid());
    check("and is told as length 0", says("g w 200 1", want) && says("s u 0 0", "ok") && set(fd, F_UNLCK, 0, 0) == 0);
    lseek(fd, 50, SEEK_SET);
    check("from the offset, backwards", range(fd, F_SETLK, F_WRLCK, SEEK_CUR, 0, -10, NULL) == 0 && says("s w 39 1", "ok") && says("s w 40 1", "busy") &&
                                        says("s w 49 1", "busy") && says("s w 50 1", "ok") && says("s u 0 0", "ok") && set(fd, F_UNLCK, 0, 0) == 0);
    check("from the file's end", range(fd, F_SETLK, F_WRLCK, SEEK_END, -5, 5, NULL) == 0 && says("s w 995 1", "busy") && says("s w 994 1", "ok") &&
                                 says("s w 1000 1", "ok") && says("s u 0 0", "ok") && set(fd, F_UNLCK, 0, 0) == 0);
    check("before the file's start is no range", set(fd, F_WRLCK, -1, 5) < 0 && errno == EINVAL);
}

static void owners(int fd)
{
    int other = open(s_file, O_RDWR), ro = open(s_file, O_RDONLY);
    check("a process does not stand in its own way", set(fd, F_WRLCK, 0, 10) == 0 && set(other, F_WRLCK, 0, 10) == 0);
    check("closing any descriptor of the file drops its locks", says("s w 0 1", "busy") && close(other) == 0 && says("s w 0 1", "ok") && says("s u 0 0", "ok"));
    check("a write lock takes a descriptor that writes", set(ro, F_WRLCK, 0, 1) < 0 && errno == EBADF && set(ro, F_RDLCK, 0, 1) == 0);
    close(ro);
    check("the other's go when it closes", says("s w 0 10", "ok") && set(fd, F_WRLCK, 0, 1) < 0 && says("c", "ok") && set(fd, F_WRLCK, 0, 1) == 0);
    check("when it ends", set(fd, F_UNLCK, 0, 0) == 0 && says("o", "ok") && says("s w 0 10", "ok") && set(fd, F_WRLCK, 0, 1) < 0 && peer_end(0) == 0 && set(fd, F_WRLCK, 0, 1) == 0);
    set(fd, F_UNLCK, 0, 0);
    check("and when it is killed", peer_start() && says("s w 0 10", "ok") && set(fd, F_WRLCK, 0, 1) < 0 && WIFSIGNALED(peer_end(SIGKILL)) && set(fd, F_WRLCK, 0, 1) == 0);
    set(fd, F_UNLCK, 0, 0);
    check("another starts", peer_start());
}

static void waits(int fd)
{
    struct sigaction sa = { .sa_handler = on_alarm }, was;

    set(fd, F_WRLCK, 0, 10);
    tell("w w 5 1");
    const bool slept = answer(300)[0] == '\0';
    set(fd, F_UNLCK, 0, 10);
    check("F_SETLKW sleeps until the lock goes", slept && strcmp(answer(2000), "ok") == 0);

    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &was);
    alarm(1);
    check("a signal ends the wait", range(fd, F_SETLKW, F_WRLCK, SEEK_SET, 5, 1, NULL) < 0 && errno == EINTR);
    sigaction(SIGALRM, &was, NULL);
    check("and leaves nothing behind", says("s u 0 0", "ok") && says("g w 0 0", "free"));

    set(fd, F_WRLCK, 0, 1);
    const bool theirs = says("s w 1 1", "ok");
    tell("w w 0 1");
    const bool asleep = answer(300)[0] == '\0';
    check("each waiting for the other is a deadlock, and said", theirs && asleep && range(fd, F_SETLKW, F_WRLCK, SEEK_SET, 1, 1, NULL) < 0 && errno == EDEADLK);
    set(fd, F_UNLCK, 0, 0);
    check("which giving way ends", strcmp(answer(2000), "ok") == 0 && says("s u 0 0", "ok"));
}

static void whole(int fd)
{
    int other = open(s_file, O_RDWR), twin;
    char lock[8], share[8];
    snprintf(lock, sizeof(lock), "f %d", LOCK_EX | LOCK_NB);
    snprintf(share, sizeof(share), "f %d", LOCK_SH | LOCK_NB);

    check("flock() keeps another process off", flock(fd, LOCK_EX) == 0 && says(lock, "busy") && says(share, "busy"));
    check("and this one's other open", flock(other, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK);
    check("fcntl()'s locks do not see it", says("s w 0 0", "ok") && says("s u 0 0", "ok"));
    check("a duplicate holds the same one", (twin = dup(fd)) >= 0 && flock(twin, LOCK_EX | LOCK_NB) == 0 && close(twin) == 0 && says(share, "busy"));
    check("made a shared one, it is shared", flock(fd, LOCK_SH) == 0 && says(share, "ok") && flock(other, LOCK_SH | LOCK_NB) == 0);
    check("and not made exclusive again past the others", flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
    check("closing another open leaves it", flock(fd, LOCK_SH) == 0 && close(other) == 0 && says(lock, "busy"));
    snprintf(share, sizeof(share), "f %d", LOCK_EX);
    tell(share);
    const bool slept = answer(300)[0] == '\0';
    flock(fd, LOCK_UN);
    check("without LOCK_NB it sleeps until it may", slept && strcmp(answer(2000), "ok") == 0);
    snprintf(share, sizeof(share), "f %d", LOCK_UN);
    check("and lets go", says(share, "ok") && flock(fd, LOCK_EX | LOCK_NB) == 0 && flock(fd, LOCK_UN) == 0);
    check("another operation is none", flock(fd, 0) < 0 && errno == EINVAL);
}

static void open_files(int fd)
{
    const int other = open(s_file, O_RDWR), twin = dup(fd);
    struct flock l;
    check("an open file's lock is not its process's", range(fd, F_OFD_SETLK, F_WRLCK, SEEK_SET, 0, 10, NULL) == 0 &&
                                                       range(other, F_OFD_SETLK, F_WRLCK, SEEK_SET, 0, 1, NULL) < 0 && errno == EAGAIN && set(other, F_WRLCK, 0, 1) < 0);
    check("it is told as nobody's", range(other, F_OFD_GETLK, F_WRLCK, SEEK_SET, 0, 1, &l) == 0 && l.l_type == F_WRLCK && l.l_len == 10 && l.l_pid == -1 && says("g w 0 1", "w 0 10 -1"));
    check("and stays when a duplicate closes", close(twin) == 0 && says("s w 0 1", "busy"));
    check("or another open", close(other) == 0 && says("s w 0 1", "busy") && range(fd, F_OFD_SETLK, F_UNLCK, SEEK_SET, 0, 0, NULL) == 0 && says("s w 0 1", "ok") && says("s u 0 0", "ok"));
}

int cmd_locks(const char *self, const char *file)
{
    static char fill[1000];
    s_self = self;
    s_file = file;
    int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, fill, sizeof(fill)) != (ssize_t)sizeof(fill) || !peer_start()) {
        printf("locks: could not start: %s\n", strerror(errno));
        return 1;
    }
    ranges(fd);
    owners(fd);
    waits(fd);
    whole(fd);
    open_files(fd);

    /* The file, not its name. */
    char to[128];
    snprintf(to, sizeof(to), "%s.moved", file);
    set(fd, F_WRLCK, 0, 0);
    check("a lock follows a rename", rename(file, to) == 0 && says("s w 0 1", "busy"));
    check("and outlives the name", unlink(to) == 0 && says("s w 0 1", "busy") && set(fd, F_UNLCK, 0, 0) == 0 && says("s w 0 1", "ok"));
    peer_end(0);
    close(fd);
    printf("locks: %d of %d as Linux\n", s_done - s_bad, s_done);
    return s_bad != 0;
}

#ifdef LOCKS_MAIN
int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "locks-peer") == 0) {
        return locks_peer(argv[2]);
    }
    return cmd_locks(argv[0], (argc > 1) ? argv[1] : "/tmp/locks-file");
}
#endif
