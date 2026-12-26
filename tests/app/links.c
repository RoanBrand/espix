/*
 * Symbolic links: testapp links <dir>, an empty directory. Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -DLINKS_MAIN -o links tests/app/links.c && mkdir /tmp/l && ./links /tmp/l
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
#include <sys/stat.h>
#include <sys/time.h>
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

#ifdef LINKS_MAIN
int main(int argc, char **argv)
{
    return cmd_links(argv[0], (argc > 1) ? argv[1] : ".");
}
#endif
