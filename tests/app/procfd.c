/*
 * /proc/<pid>/fd and exe: testapp procfd <dir>, an empty directory. Nothing here is espix's, so Linux can be asked what the
 * answers are:
 *
 *   cc -DPROCFD_MAIN -o procfd tests/app/procfd.c && mkdir /tmp/pf && ./procfd /tmp/pf       (not as root, who may look anywhere)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "peer.h"

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

static char s_dir[PATH_MAX];

static const char *link_of(long pid, int fd)
{
    static char to[PATH_MAX + 32];
    char at[64];
    snprintf(at, sizeof(at), "/proc/%ld/fd/%d", pid, fd);
    const ssize_t n = readlink(at, to, sizeof(to) - 1);
    to[(n > 0) ? n : 0] = '\0';
    return to;
}

/* Whether fd's link is `name` in the test's directory, and `after`. */
static bool leads(int fd, const char *name, const char *after)
{
    static char want[PATH_MAX + 32];
    snprintf(want, sizeof(want), "%s/%s%s", s_dir, name, after);
    return strcmp(link_of(getpid(), fd), want) == 0;
}

static bool numbered(int fd, const char *kind)
{
    char want[48];
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return false;
    }
    snprintf(want, sizeof(want), "%s:[%lu]", kind, (unsigned long)st.st_ino);
    return st.st_ino != 0 && strcmp(link_of(getpid(), fd), want) == 0;
}

int cmd_procfd(const char *self, const char *dir)
{
    struct stat st, on;
    char at[64], buf[16] = "";

    check_start("procfd", self, dir);
    if (chdir(dir) != 0 || getcwd(s_dir, sizeof(s_dir)) == NULL) {
        printf("procfd: could not start: %s\n", strerror(errno));
        return 1;
    }
    const int f = open("a", O_RDWR | O_CREAT, 0644);
    check("a file's link is its path", f >= 0 && write(f, "text", 4) == 4 && leads(f, "a", ""));
    snprintf(at, sizeof(at), "/proc/self/fd/%d", f);
    check("it is a symbolic link, and stat() goes through it", lstat(at, &st) == 0 && S_ISLNK(st.st_mode) && stat(at, &st) == 0
                                                                    && fstat(f, &on) == 0 && st.st_ino == on.st_ino && S_ISREG(st.st_mode));
    const int again = open(at, O_RDONLY);
    check("open() of it is the file", again >= 0 && pread(again, buf, 4, 0) == 4 && strcmp(buf, "text") == 0 && close(again) == 0);
    check("it follows a rename", rename("a", "b") == 0 && leads(f, "b", ""));
    check("and says when the file is removed", unlink("b") == 0 && leads(f, "b", " (deleted)"));

    const int d = open(".", O_RDONLY | O_DIRECTORY);
    check("a directory's is its path", d >= 0 && strcmp(link_of(getpid(), d), s_dir) == 0);
    int p[2] = { -1, -1 }, s[2] = { -1, -1 };
    check("a pipe's has its number, the same for both ends", pipe(p) == 0 && numbered(p[0], "pipe") && numbered(p[1], "pipe") && fstat(p[0], &st) == 0
                                                                  && fstat(p[1], &on) == 0 && st.st_ino == on.st_ino);
    check("a socket's its own", socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 && numbered(s[0], "socket") && numbered(s[1], "socket") && fstat(s[0], &st) == 0
                                     && fstat(s[1], &on) == 0 && st.st_ino != on.st_ino);
    const int n = (mkfifo("ff", 0600) == 0) ? open("ff", O_RDWR) : -1;
    check("a named pipe's is its path", n >= 0 && leads(n, "ff", ""));
    const int z = open("/dev/null", O_RDWR);
    check("a device's too", z >= 0 && strcmp(link_of(getpid(), z), "/dev/null") == 0);

    unsigned have = 0, want = 0;
    DIR *const list = opendir("/proc/self/fd");
    bool links = list != NULL;
    for (const struct dirent *e; list != NULL && (e = readdir(list)) != NULL; ) {
        if (e->d_name[0] != '.') {
            links = links && e->d_type == DT_LNK;
            have |= 1u << atoi(e->d_name);
        }
    }
    for (int i = 0; i < 32; i++) {
        want |= (fcntl(i, F_GETFD) >= 0) ? 1u << i : 0;
    }
    check("the folder lists what is open, and nothing else", links && have == want);
    if (list != NULL) {
        closedir(list);
    }
    snprintf(at, sizeof(at), "/proc/%ld/fd", (long)getpid());
    check("only its owner may look", stat(at, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0500 && st.st_uid == geteuid()
                                         && opendir("/proc/1/fd") == NULL && errno == EACCES);
    snprintf(at, sizeof(at), "/proc/self/fd/%d", z);
    check("one that is closed is not there", close(z) == 0 && FAILS(ENOENT, readlink(at, buf, sizeof(buf))) && FAILS(ENOENT, lstat(at, &st)));
    check("exe is a link to the program", lstat("/proc/self/exe", &st) == 0 && S_ISLNK(st.st_mode) && stat("/proc/self/exe", &st) == 0
                                              && stat(self, &on) == 0 && st.st_ino == on.st_ino);
    close(f), close(d), close(p[0]), close(p[1]), close(s[0]), close(s[1]), close(n);
    return check_end();
}

#ifdef PROCFD_MAIN
int main(int argc, char **argv)
{
    return (argc == 2) ? cmd_procfd(argv[0], argv[1]) : 2;
}
#endif
