/*
 * Symbolic links, and files with more than one name: testapp links|hardlinks <dir>, an empty directory. Nothing here is
 * espix's, so Linux can be asked what the answers are:
 *
 *   cc -DLINKS_MAIN -o links tests/app/links.c && mkdir /tmp/l /tmp/h && ./links links /tmp/l && ./links hardlinks /tmp/h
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
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "peer.h"

static bool put(const char *path, const char *text)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0640);
    const bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    return fd >= 0 && close(fd) == 0 && ok;
}

static bool holds(const char *path, const char *text)
{
    char buf[64] = "";
    const int fd = open(path, O_RDONLY);
    const ssize_t n = (fd >= 0) ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0) {
        close(fd);
    }
    return n >= 0 && strcmp(buf, text) == 0;
}

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

static int type_of(const char *dir, const char *name)
{
    DIR *const d = opendir(dir);
    int type = -1;
    for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        if (strcmp(e->d_name, name) == 0) {
            type = e->d_type;
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    return type;
}

int cmd_links(const char *self, const char *dir)
{
    static char buf[PATH_MAX], path[PATH_MAX], top[PATH_MAX];
    struct stat st, on;

    check_start("links", self, dir);
    if (chdir(dir) != 0 || realpath(".", top) == NULL || mkdir("d", 0755) != 0 || mkdir("d/sub", 0755) != 0 ||
        !put("f", "file") || !put("d/g", "inner") || !put("d/sub/h", "deep")) {
        printf("links: could not start: %s\n", strerror(errno));
        return 1;
    }

    check("symlink() makes one, and what it leads to need not be there",
          symlink("f", "lf") == 0 && symlink("d", "ld") == 0 && symlink("gone", "dangling") == 0);
    check("a name that is taken is EEXIST, a link's own as well",
          FAILS(EEXIST, symlink("x", "f")) && FAILS(EEXIST, symlink("x", "dangling")) && FAILS(EEXIST, mkdir("ld", 0755)));
    check("an empty target is ENOENT", FAILS(ENOENT, symlink("", "e")));

    check("lstat() sees the link", lstat("lf", &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 1 && (st.st_mode & 0777) == 0777);
    check("stat() what it leads to", stat("lf", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 4 && stat("f", &on) == 0
                                         && st.st_ino == on.st_ino && (st.st_mode & 0777) == 0640);
    check("stat() of one that leads nowhere is ENOENT", FAILS(ENOENT, stat("dangling", &st)) && lstat("dangling", &st) == 0);
    check("readlink() gives the target, without a NUL and cut to the buffer",
          (memset(buf, '#', 8), readlink("dangling", buf, 8) == 4) && memcmp(buf, "gone#", 5) == 0
              && readlink("dangling", buf, 2) == 2 && memcmp(buf, "go", 2) == 0);
    check("readlink() of a file is EINVAL, of nothing ENOENT", FAILS(EINVAL, readlink("f", buf, 8)) && FAILS(ENOENT, readlink("no", buf, 8)));
    check("a listing says it is a link", type_of(".", "lf") == DT_LNK && type_of(".", "f") == DT_REG && type_of(".", "ld") == DT_LNK);

    check("open() reads through it", holds("lf", "file"));
    check("and writes through it", put("lf", "again") && holds("f", "again") && lstat("lf", &st) == 0 && S_ISLNK(st.st_mode));
    check("O_CREAT through one that leads nowhere makes what it names", put("dangling", "made") && holds("gone", "made"));
    check("O_EXCL does not follow it", FAILS(EEXIST, open("dangling", O_WRONLY | O_CREAT | O_EXCL, 0644)));
    check("O_NOFOLLOW is ELOOP on a link, and nothing on a file",
          FAILS(ELOOP, open("lf", O_RDONLY | O_NOFOLLOW)) && close(open("f", O_RDONLY | O_NOFOLLOW)) == 0);

    check("a path goes on through a link to a directory", holds("ld/g", "inner") && holds("ld/sub/h", "deep"));
    check("a file made there is in the directory", put("ld/new", "n") && holds("d/new", "n") && unlink("ld/new") == 0
                                                       && FAILS(ENOENT, stat("d/new", &st)));
    check("one to a file does not", FAILS(ENOTDIR, stat("lf/x", &st)));
    check("a slash after it follows", lstat("ld/", &st) == 0 && S_ISDIR(st.st_mode) && FAILS(ENOTDIR, lstat("lf/", &st)));

    check("a link to a link, relative to where each is", symlink("sub/h", "d/lh") == 0 && symlink("d/lh", "l2") == 0 && holds("l2", "deep"));
    snprintf(path, sizeof(path), "%s/d/g", top);
    check("an absolute target", symlink(path, "d/sub/abs") == 0 && holds("ld/sub/abs", "inner"));
    check("a target with ..", symlink("../../f", "d/sub/up") == 0 && holds("d/sub/up", "again"));
    check(".. after a link is the parent of what it leads to",
          symlink("d/sub", "ls") == 0 && holds("ls/../g", "inner") && FAILS(ENOENT, stat("ls/../f", &st)));

    check("two that lead to each other are ELOOP",
          symlink("b", "a") == 0 && symlink("a", "b") == 0 && FAILS(ELOOP, stat("a", &st)) && FAILS(ELOOP, open("a", O_RDONLY))
              && FAILS(ELOOP, stat("a/x", &st)) && lstat("a", &st) == 0);
    check("and one to itself", symlink("s", "s") == 0 && FAILS(ELOOP, stat("s", &st)) && unlink("s") == 0);

    check("chdir() to a link is to the directory", chdir("ls") == 0 && getcwd(buf, sizeof(buf)) != NULL
                                                       && (snprintf(path, sizeof(path), "%s/d/sub", top), strcmp(buf, path) == 0)
                                                       && holds("../g", "inner") && chdir(top) == 0);
    const int here = open(".", O_RDONLY | O_DIRECTORY), file = open("f", O_RDONLY);
    check("fchdir() goes back to an open directory", chdir("/") == 0 && fchdir(here) == 0 && getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, top) == 0);
    check("and to nothing else", FAILS(ENOTDIR, fchdir(file)) && FAILS(EBADF, fchdir(99)));
    check("fstat() of an open directory is stat() of its name", fstat(here, &st) == 0 && stat(top, &on) == 0 && st.st_ino == on.st_ino && st.st_dev == on.st_dev
                                                     && st.st_uid == on.st_uid && st.st_mode == on.st_mode && st.st_mtime == on.st_mtime);
    close(here);
    close(file);
    check("getcwd() in a directory deleted since is ENOENT", mkdir("left", 0755) == 0 && chdir("left") == 0 && rmdir("../left") == 0
                                                                 && getcwd(buf, sizeof(buf)) == NULL && errno == ENOENT && chdir(top) == 0);
    check("realpath() follows them all", realpath("ls/up", buf) != NULL && (snprintf(path, sizeof(path), "%s/f", top), strcmp(buf, path) == 0)
                                             && realpath("a", buf) == NULL && errno == ELOOP);

    check("rename() moves the link", rename("lf", "lf2") == 0 && lstat("lf2", &st) == 0 && S_ISLNK(st.st_mode) && holds("lf2", "again")
                                         && FAILS(ENOENT, lstat("lf", &st)));
    check("and replaces one, not what it leads to", put("other", "o") && rename("other", "lf2") == 0 && holds("lf2", "o") && holds("f", "again"));
    check("chmod() changes what it leads to", symlink("f", "lm") == 0 && chmod("lm", 0600) == 0 && stat("f", &st) == 0
                                                  && (st.st_mode & 0777) == 0600 && lstat("lm", &st) == 0 && S_ISLNK(st.st_mode));
    const struct timeval old[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
    check("lutimes() the link's own time", lutimes("lm", old) == 0 && lstat("lm", &st) == 0 && st.st_mtime == 1000000000
                                               && stat("lm", &st) == 0 && st.st_mtime != 1000000000);
    check("truncate() what it leads to", truncate("lm", 2) == 0 && holds("f", "ag"));

    check("rmdir() of a link is ENOTDIR", FAILS(ENOTDIR, rmdir("ld")));
    check("unlink() removes the link alone", unlink("ld") == 0 && unlink("lm") == 0 && holds("d/g", "inner") && holds("f", "ag"));

    const int d = open("ls", O_RDONLY | O_DIRECTORY);
    check("the at-calls, from a directory opened through a link",
          d >= 0 && symlinkat("../g", d, "at") == 0 && readlinkat(d, "at", buf, 8) == 4 && fstatat(d, "at", &st, 0) == 0 && st.st_size == 5
              && fstatat(d, "at", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode) && holds("d/sub/at", "inner")
              && unlinkat(d, "at", 0) == 0);
    close(d);
    return check_end();
}

/* How many names the file at `path` has, or -1; itself, not what a link leads to. */
static int names_of(const char *path)
{
    struct stat st;
    return (lstat(path, &st) == 0) ? (int)st.st_nlink : -1;
}

static bool same(const char *a, const char *b)
{
    struct stat sa, sb;
    return lstat(a, &sa) == 0 && lstat(b, &sb) == 0 && sa.st_ino == sb.st_ino && sa.st_nlink == sb.st_nlink
           && sa.st_size == sb.st_size && sa.st_mode == sb.st_mode && sa.st_mtime == sb.st_mtime;
}

static ino_t listed_ino(const char *dir, const char *name)
{
    DIR *const d = opendir(dir);
    ino_t ino = 0;
    for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        if (strcmp(e->d_name, name) == 0) {
            ino = e->d_ino;
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    return ino;
}

static bool fd_holds(int fd, const char *text)
{
    char buf[64] = "";
    return pread(fd, buf, sizeof(buf) - 1, 0) >= 0 && strcmp(buf, text) == 0;
}

static int names_of_fd(int fd)
{
    struct stat st;
    return (fstat(fd, &st) == 0) ? (int)st.st_nlink : -1;
}

/* A stream socket at `path`, bound or connected. */
static int sock_at(const char *path, int (*how)(int, const struct sockaddr *, socklen_t))
{
    struct sockaddr_un at = { .sun_family = AF_UNIX };
    strncpy(at.sun_path, path, sizeof(at.sun_path) - 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && how(fd, (struct sockaddr *)&at, sizeof(at)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int cmd_hardlinks(const char *self, const char *dir)
{
    struct stat st, on;

    check_start("hardlinks", self, dir);
    if (chdir(dir) != 0 || mkdir("d", 0755) != 0 || !put("f", "file") || names_of("f") != 1 || !FAILS(ENOENT, stat("g", &st))) {
        printf("hardlinks: could not start: %s\n", strerror(errno));
        return 1;
    }

    check("link() gives a file a second name", link("f", "g") == 0 && same("f", "g") && names_of("f") == 2 && holds("g", "file"));
    check("and a third, in a directory", link("g", "d/h") == 0 && same("f", "d/h") && names_of("f") == 3 && names_of("g") == 3);
    check("a listing has the file under each", listed_ino(".", "f") == listed_ino(".", "g") && listed_ino("d", "h") == listed_ino(".", "f")
                                                   && listed_ino(".", "f") != 0 && type_of("d", "h") == DT_REG);
    check("what is written by one name is read by another", put("g", "more text") && holds("f", "more text") && holds("d/h", "more text")
                                                                && stat("f", &st) == 0 && st.st_size == 9);
    check("chmod() is of the file", chmod("f", 0604) == 0 && stat("g", &st) == 0 && (st.st_mode & 0777) == 0604 && same("g", "d/h"));
    const struct timeval old[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
    check("and so are its times", utimes("d/h", old) == 0 && stat("f", &st) == 0 && st.st_mtime == 1000000000);
    check("truncate() too", truncate("f", 4) == 0 && holds("g", "more") && stat("d/h", &st) == 0 && st.st_size == 4);

    check("a name that is taken is EEXIST, its own as well", symlink("gone", "dangling") == 0 && FAILS(EEXIST, link("f", "g"))
              && FAILS(EEXIST, link("f", "f")) && FAILS(EEXIST, link("f", "d")) && FAILS(EEXIST, link("f", "dangling")));
    check("a file or a directory that is not there is ENOENT", FAILS(ENOENT, link("no", "n")) && FAILS(ENOENT, link("f", "no/n"))
                                                                    && FAILS(ENOENT, link("", "n")) && FAILS(ENOENT, link("f", "")));
    check("below a file is ENOTDIR", FAILS(ENOTDIR, link("f/x", "n")) && FAILS(ENOTDIR, link("f", "g/n")));
    check("a directory has one name", FAILS(EPERM, link("d", "d2")) && FAILS(ENOENT, lstat("d2", &st)));
    check("and what fails leaves the count", names_of("f") == 3);

    check("unlink() takes one name", unlink("f") == 0 && FAILS(ENOENT, stat("f", &st)) && names_of("g") == 2 && holds("g", "more"));
    check("and the last but one", unlink("d/h") == 0 && names_of("g") == 1 && holds("g", "more"));
    check("a file made by the old name is another", put("f", "new") && holds("g", "more") && names_of("f") == 1 && !same("f", "g"));

    check("rename() to another name of the file leaves both", link("g", "h") == 0 && rename("g", "h") == 0 && names_of("g") == 2 && same("g", "h"));
    check("over one of two, the other keeps the file", rename("f", "h") == 0 && holds("h", "new") && holds("g", "more")
                                                            && names_of("g") == 1 && names_of("h") == 1);
    check("a name that moves is still a name", link("g", "i") == 0 && rename("i", "d/i") == 0 && same("g", "d/i") && names_of("g") == 2
                                                   && rename("d", "e") == 0 && same("g", "e/i") && rename("e", "d") == 0);

    /* g and d/i: open by both. */
    int a = open("g", O_RDWR), b = open("d/i", O_RDWR);
    check("opens by two names are of one file", a >= 0 && b >= 0 && fstat(a, &st) == 0 && fstat(b, &on) == 0 && st.st_ino == on.st_ino);
    check("a write shows at once in the other", pwrite(a, "written", 7, 0) == 7 && fd_holds(b, "written") && stat("d/i", &st) == 0
                                                    && st.st_size == 7 && stat("g", &st) == 0 && st.st_size == 7);
    check("and ftruncate()", ftruncate(b, 5) == 0 && fd_holds(a, "writt") && fstat(a, &st) == 0 && st.st_size == 5);
    check("a lock by one name holds against the other", flock(a, LOCK_EX) == 0 && FAILS(EWOULDBLOCK, flock(b, LOCK_EX | LOCK_NB))
                                                            && flock(a, LOCK_UN) == 0 && flock(b, LOCK_EX | LOCK_NB) == 0);
    char *const ma = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, a, 0);
    char *const mb = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, b, 0);
    check("mappings by both are one", ma != MAP_FAILED && mb != MAP_FAILED && (ma[0] = 'W', mb[0] == 'W') && fd_holds(b, "Writt"));
    if (ma != MAP_FAILED && mb != MAP_FAILED) {
        munmap(ma, 4096);
        munmap(mb, 4096);
    }

    check("the open file outlives a name", unlink("g") == 0 && names_of_fd(a) == 1 && names_of_fd(b) == 1 && names_of("d/i") == 1);
    check("and is the same by the other", pwrite(a, "after", 5, 0) == 5 && holds("d/i", "after") && stat("d/i", &st) == 0 && st.st_size == 5);
    check("which can have another", link("d/i", "j") == 0 && names_of("j") == 2 && names_of_fd(a) == 2 && holds("j", "after"));
    check("a write after stat() is seen by it", names_of("d/i") == 2 && unlink("j") == 0 && names_of("d/i") == 1 && pwrite(b, "longer than it was", 18, 0) == 18
                                                    && stat("d/i", &st) == 0 && st.st_size == 18);
    check("without a name it has none", unlink("d/i") == 0 && names_of_fd(a) == 0 && names_of_fd(b) == 0 && fd_holds(a, "longer than it was"));
    check("until its last close", close(a) == 0 && fd_holds(b, "longer than it was") && close(b) == 0);

    /* How a program makes a file whole at once: musl's sem_open(). */
    a = open("tmp", O_RDWR | O_CREAT | O_EXCL, 0644);
    check("made by one name and given another", a >= 0 && write(a, "whole", 5) == 5 && link("tmp", "whole") == 0 && unlink("tmp") == 0
                                                    && holds("whole", "whole") && names_of("whole") == 1);
    check("a file open by a name that is gone is still that file", (b = open("whole", O_RDWR)) >= 0 && pwrite(b, "W", 1, 0) == 1 && fd_holds(a, "Whole"));
    check("rename() onto its name leaves it to its holders", put("tmp", "next") && rename("tmp", "whole") == 0 && holds("whole", "next")
                                                                  && fd_holds(a, "Whole") && names_of_fd(b) == 0);
    close(a);
    close(b);

    check("a symbolic link itself has the second name", put("t", "target") && symlink("t", "s") == 0 && link("s", "s2") == 0 && names_of("s2") == 2
              && lstat("s2", &st) == 0 && S_ISLNK(st.st_mode) && holds("s2", "target") && names_of("t") == 1);
    check("or what it leads to, with AT_SYMLINK_FOLLOW", linkat(AT_FDCWD, "s", AT_FDCWD, "t2", AT_SYMLINK_FOLLOW) == 0 && same("t", "t2")
                                                              && names_of("t") == 2);
    check("another flag is EINVAL", FAILS(EINVAL, linkat(AT_FDCWD, "t", AT_FDCWD, "t3", 1)));
    const int in = open("d", O_RDONLY | O_DIRECTORY);
    check("linkat() goes from a directory to another", linkat(AT_FDCWD, "t", in, "x", 0) == 0 && linkat(in, "x", in, "y", 0) == 0
                                                            && same("t", "d/y") && names_of("t") == 4);
    close(in);

    const int door = sock_at("door", bind);
    check("a socket answers by its second name", door >= 0 && listen(door, 1) == 0 && link("door", "d/door") == 0 && unlink("door") == 0
                                                      && names_of("d/door") == 1 && (a = sock_at("d/door", connect)) >= 0 && close(a) == 0);
    close(door);
    return check_end();
}

#ifdef LINKS_MAIN
int main(int argc, char **argv)
{
    if (argc != 3) {
        return 2;
    }
    return (strcmp(argv[1], "hardlinks") == 0) ? cmd_hardlinks(argv[0], argv[2]) : cmd_links(argv[0], argv[2]);
}
#endif
