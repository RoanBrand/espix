/*
 * Named pipes: testapp fifo <dir>, an empty directory. Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -DFIFO_MAIN -o fifo tests/app/fifo.c && mkdir /tmp/f && ./fifo /tmp/f        (not as root, who may make a device)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "peer.h"

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

static short events(int fd)
{
    struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
    return (poll(&p, 1, 0) >= 0) ? p.revents & (POLLIN | POLLOUT | POLLHUP | POLLERR) : -1;
}

static bool reads(int fd, const char *want)
{
    char buf[64] = "";
    return read(fd, buf, sizeof(buf) - 1) == (ssize_t)strlen(want) && strcmp(buf, want) == 0;
}

static bool writes(int fd, const char *text)
{
    return write(fd, text, strlen(text)) == (ssize_t)strlen(text);
}

static int type_in(const char *dir, const char *name)
{
    DIR *const d = opendir(dir);
    int type = -1;
    for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        type = (strcmp(e->d_name, name) == 0) ? e->d_type : type;
    }
    if (d != NULL) {
        closedir(d);
    }
    return type;
}

/* Whether the other process has something to say within ms. */
static bool peer_quiet(int ms)
{
    struct pollfd p = { .fd = s_peer.from, .events = POLLIN };
    return poll(&p, 1, ms) == 0;
}

static bool peer_told(const char *want)
{
    char buf[16] = "";
    return !peer_quiet(3000) && read(s_peer.from, buf, sizeof(buf) - 1) > 0 && strcmp(buf, want) == 0;
}

static void on_alarm(int sig)
{
    (void)sig;
}

/* The other process: `r` or `w` opens the pipe that way, waiting, and says so; then it writes "peer" or says what it read. */
int fifo_peer(const char *path)
{
    char cmd;
    while (read(0, &cmd, 1) == 1) {
        if (cmd != 'r' && cmd != 'w') {
            continue;
        }
        const int fd = open(path, (cmd == 'r') ? O_RDONLY : O_WRONLY);
        printf("open\n");
        fflush(stdout);
        char buf[16] = "";
        if (cmd == 'w') {
            (void)!write(fd, "peer", 4);
        } else {
            (void)!read(fd, buf, sizeof(buf) - 1);
            printf("%s\n", buf);
            fflush(stdout);
        }
        close(fd);
    }
    return 0;
}

int cmd_fifo(const char *self, const char *dir)
{
    static char path[512];
    struct stat st, on;
    int n = 0;

    snprintf(path, sizeof(path), "%s/p", dir);
    check_start("fifo", self, path);
    signal(SIGPIPE, SIG_IGN);
    umask(022);
    if (chdir(dir) != 0 || mkdir("d", 0755) != 0) {
        printf("fifo: could not start: %s\n", strerror(errno));
        return 1;
    }

    check("mkfifo() makes one", mkfifo("p", 0666) == 0 && stat("p", &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 0777) == 0644
                                    && st.st_size == 0 && st.st_nlink == 1 && st.st_uid == geteuid());
    check("a name that is taken is EEXIST, a directory that is not there ENOENT", FAILS(EEXIST, mkfifo("p", 0600)) && FAILS(EEXIST, mkfifo("d", 0600))
                                                                                     && FAILS(ENOENT, mkfifo("no/p", 0600)));
    check("a listing says what it is", type_in(".", "p") == DT_FIFO);
    check("chmod() keeps it one", chmod("p", 0600) == 0 && stat("p", &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 0777) == 0600);

    check("O_WRONLY | O_NONBLOCK is ENXIO with nobody to read", FAILS(ENXIO, open("p", O_WRONLY | O_NONBLOCK)));
    int r = open("p", O_RDONLY | O_NONBLOCK);
    check("O_RDONLY | O_NONBLOCK does not wait", r >= 0);
    check("read() without a writer is the end, and poll() says nothing yet", reads(r, "") && events(r) == 0);
    int w = open("p", O_WRONLY | O_NONBLOCK);
    check("and now it opens to write", w >= 0);
    check("read() of an empty one with a writer is EAGAIN", FAILS(EAGAIN, read(r, path, 1)) && events(r) == 0 && events(w) == POLLOUT);
    check("what is written is read", writes(w, "hello") && events(r) == POLLIN && ioctl(r, FIONREAD, &n) == 0 && n == 5 && reads(r, "hello"));
    check("fstat() is of the file", fstat(r, &st) == 0 && stat("p", &on) == 0 && S_ISFIFO(st.st_mode) && st.st_ino == on.st_ino && st.st_dev == on.st_dev
                                        && fstat(w, &st) == 0 && st.st_ino == on.st_ino);
    check("lseek() is ESPIPE, mmap() ENODEV", FAILS(ESPIPE, lseek(r, 0, SEEK_SET)) && FAILS(ENODEV, mmap(NULL, 4096, PROT_READ, MAP_SHARED, r, 0)));
    check("each open is for what it asked", FAILS(EBADF, write(r, "x", 1)) && FAILS(EBADF, read(w, path, 1)));

    int r2 = open("p", O_RDONLY);
    check("each open has flags of its own", r2 >= 0 && !(fcntl(r2, F_GETFL) & O_NONBLOCK) && (fcntl(r, F_GETFL) & O_NONBLOCK)
                                                && fcntl(r2, F_SETFL, O_NONBLOCK) == 0 && fcntl(r, F_SETFL, 0) == 0
                                                && (fcntl(r2, F_GETFL) & O_NONBLOCK) && !(fcntl(r, F_GETFL) & O_NONBLOCK)
                                                && fcntl(r, F_SETFL, O_NONBLOCK) == 0);
    check("two readers share what comes", writes(w, "abcd") && read(r, path, 2) == 2 && memcmp(path, "ab", 2) == 0 && reads(r2, "cd"));
    close(r2);

    check("after the writer the rest is read, then the end", writes(w, "last") && close(w) == 0 && events(r) == (POLLIN | POLLHUP) && reads(r, "last")
                                                                  && events(r) == POLLHUP && reads(r, ""));
    w = open("p", O_WRONLY);
    check("a writer that comes later begins again", w >= 0 && events(r) == 0 && writes(w, "again") && reads(r, "again"));
    fd_set in;
    FD_ZERO(&in);
    FD_SET(r, &in);
    struct timeval none = { 0, 0 };
    check("select() as poll()", select(r + 1, &in, NULL, NULL, &none) == 0 && writes(w, "s") && (FD_SET(r, &in), select(r + 1, &in, NULL, NULL, &none) == 1)
                                    && reads(r, "s"));
    static char lots[70000];
    fcntl(w, F_SETFL, O_NONBLOCK);
    check("a full one is EAGAIN, and does not poll as writable", write(w, lots, sizeof(lots)) > 0 && FAILS(EAGAIN, write(w, lots, 512)) && events(w) == 0);
    fcntl(w, F_SETFL, 0);
    close(r);
    check("a write with nobody left to read is EPIPE", FAILS(EPIPE, write(w, "x", 1)) && FAILS(EPIPE, write(w, lots, 512)) && (events(w) & POLLERR));
    close(w);

    int rw = open("p", O_RDWR);
    check("O_RDWR does not wait, and is both ends", rw >= 0 && events(rw) == POLLOUT && writes(rw, "self") && events(rw) == (POLLIN | POLLOUT) && reads(rw, "self")
                                                        && (fcntl(rw, F_GETFL) & O_ACCMODE) == O_RDWR);
    check("what nobody read goes with the last close", writes(rw, "lost") && close(rw) == 0 && (r = open("p", O_RDONLY | O_NONBLOCK)) >= 0 && reads(r, ""));
    close(r);

    check("O_CREAT opens the one that is there, O_EXCL does not", (rw = open("p", O_RDWR | O_CREAT | O_TRUNC, 0644)) >= 0 && close(rw) == 0
                                                                      && FAILS(EEXIST, open("p", O_RDWR | O_CREAT | O_EXCL, 0644)));
    check("truncate() is EINVAL, O_DIRECTORY ENOTDIR", FAILS(EINVAL, truncate("p", 0)) && FAILS(ENOTDIR, open("p", O_RDONLY | O_DIRECTORY)));

    check("through a symbolic link", symlink("p", "s") == 0 && (r = open("s", O_RDONLY | O_NONBLOCK)) >= 0 && (w = open("p", O_WRONLY)) >= 0
                                         && writes(w, "link") && reads(r, "link"));
    check("by its new name", rename("p", "d/q") == 0 && (rw = open("d/q", O_WRONLY | O_NONBLOCK)) >= 0 && writes(rw, "moved") && reads(r, "moved") && close(rw) == 0);
    check("one that is removed goes on for its holders", unlink("d/q") == 0 && writes(w, "still") && reads(r, "still"));
    check("and one made by its name is another", mkfifo("d/q", 0600) == 0 && FAILS(ENXIO, open("d/q", O_WRONLY | O_NONBLOCK))
                                                     && (rw = open("d/q", O_RDWR)) >= 0 && writes(rw, "new") && FAILS(EAGAIN, read(r, path, 1)) && reads(rw, "new"));
    close(rw);
    close(r);
    close(w);
    rename("d/q", "p");

    signal(SIGALRM, SIG_DFL);
    struct sigaction sa = { .sa_handler = on_alarm };
    sigaction(SIGALRM, &sa, NULL);
    const struct itimerval soon = { .it_value = { 0, 100000 } };
    setitimer(ITIMER_REAL, &soon, NULL);
    check("a signal ends the wait of an open", FAILS(EINTR, open("p", O_RDONLY)));
    check("and nothing is left of it", FAILS(ENXIO, open("p", O_WRONLY | O_NONBLOCK)));

    snprintf(path, sizeof(path), "%s/p", dir);
    if (!peer_start("fifo-peer")) {
        check("another process", false);
        return check_end();
    }
    check("open() to read waits for a writer", write(s_peer.to, "r", 1) == 1 && peer_quiet(200) && (w = open("p", O_WRONLY)) >= 0 && peer_told("open\n")
                                                   && writes(w, "to you") && peer_told("to you\n") && close(w) == 0);
    check("open() to write waits for a reader", write(s_peer.to, "w", 1) == 1 && peer_quiet(200) && (r = open("p", O_RDONLY)) >= 0 && peer_told("open\n")
                                                    && reads(r, "peer") && reads(r, "") && close(r) == 0);
    peer_end(SIGKILL);

    const int in_d = open("d", O_RDONLY | O_DIRECTORY);
    check("mkfifoat() in a directory", mkfifoat(in_d, "at", 0600) == 0 && stat("d/at", &st) == 0 && S_ISFIFO(st.st_mode) && unlinkat(in_d, "at", 0) == 0);
    close(in_d);
    check("mknod() makes a file, a pipe or a socket's name, and no device", mknod("f", S_IFREG | 0640, 0) == 0 && stat("f", &st) == 0 && S_ISREG(st.st_mode)
              && (st.st_mode & 0777) == 0640 && mknod("g", 0600, 0) == 0 && stat("g", &st) == 0 && S_ISREG(st.st_mode)
              && mknod("p2", S_IFIFO | 0600, 0) == 0 && stat("p2", &st) == 0 && S_ISFIFO(st.st_mode)
              && mknod("so", S_IFSOCK | 0600, 0) == 0 && stat("so", &st) == 0 && S_ISSOCK(st.st_mode)
              && FAILS(EPERM, mknod("c", S_IFCHR | 0600, 0x103)) && FAILS(EPERM, mknod("dir", S_IFDIR | 0700, 0)));
    return check_end();
}

#ifdef FIFO_MAIN
int main(int argc, char **argv)
{
    return (argc == 3) ? fifo_peer(argv[2]) : (argc == 2) ? cmd_fifo(argv[0], argv[1]) : 2;
}
#endif
