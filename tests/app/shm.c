/*
 * Files in memory: testapp shm. Those of /dev/shm by name, and memfd_create()'s without one. Nothing here is espix's, so
 * Linux can be asked what the answers are:
 *
 *   cc -DSHM_MAIN -o shm tests/app/shm.c && ./shm
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>

#include "peer.h"

#define PG 4096
#define TOP "/dev/shm/espix-test"

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

static off_t size_of(int fd)
{
    struct stat st;
    return (fstat(fd, &st) == 0) ? st.st_size : -1;
}

static char *map(int fd, size_t len, int how)
{
    return mmap(NULL, len, PROT_READ | PROT_WRITE, how, fd, 0);
}

static bool holds(int fd, off_t at, const char *want)
{
    char buf[32] = "";
    const size_t n = strlen(want);
    return pread(fd, buf, n, at) == (ssize_t)n && memcmp(buf, want, n) == 0;
}

static bool puts_at(int fd, off_t at, const char *text)
{
    return pwrite(fd, text, strlen(text), at) == (ssize_t)strlen(text);
}

static bool zeros(int fd, off_t from, size_t len)
{
    char buf[256];
    while (len > 0) {
        const size_t n = (len < sizeof(buf)) ? len : sizeof(buf);
        if (pread(fd, buf, n, from) != (ssize_t)n) {
            return false;
        }
        for (size_t i = 0; i < n; i++) {
            if (buf[i] != 0) {
                return false;
            }
        }
        from += (off_t)n;
        len -= n;
    }
    return true;
}

static void named(void)
{
    struct stat st;
    shm_unlink("/espix-test");
    umask(022);
    const int fd = shm_open("/espix-test", O_CREAT | O_EXCL | O_RDWR, 0660);
    check("shm_open makes a file in /dev/shm", fd >= 0 && stat(TOP, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0640 && st.st_size == 0
              && st.st_uid == getuid());
    check("which is closed by an exec", fcntl(fd, F_GETFD) == FD_CLOEXEC);
    check("a second O_EXCL", FAILS(EEXIST, shm_open("/espix-test", O_CREAT | O_EXCL | O_RDWR, 0600)));
    check("a name that is not there", FAILS(ENOENT, shm_open("/espix-none", O_RDWR, 0)) && FAILS(ENOENT, shm_unlink("/espix-none")));
    check("a name that cannot be", FAILS(EINVAL, shm_open("/a/b", O_RDWR, 0)) && FAILS(EINVAL, shm_open("/", O_RDWR, 0)));

    check("ftruncate gives it a size, of zeros", ftruncate(fd, 3 * PG) == 0 && size_of(fd) == 3 * PG && zeros(fd, 0, 3 * PG));
    char *const m = map(fd, 3 * PG, MAP_SHARED);
    check("it is mapped", m != MAP_FAILED);
    strcpy(m + 10, "mapped");
    check("read() has what the mapping wrote", holds(fd, 10, "mapped"));
    check("and the mapping what write() did", puts_at(fd, PG - 3, "across") && memcmp(m + PG - 3, "across", 6) == 0);
    const int two = shm_open("/espix-test", O_RDWR, 0);
    char *const n = map(two, 3 * PG, MAP_SHARED);
    check("a second mapping is the same memory", n != MAP_FAILED && strcmp(n + 10, "mapped") == 0 && (n[10] = 'M', m[10] == 'M'));
    char *const p = map(fd, 3 * PG, MAP_PRIVATE);
    check("a private one is not", p != MAP_FAILED && (p[10] = 'p', m[10] == 'M') && holds(fd, 10, "Mapped"));
    munmap(p, 3 * PG);
    munmap(n, 3 * PG);
    munmap(m, 3 * PG);
    close(two);
    close(fd);

    const int re = shm_open("/espix-test", O_RDWR, 0);
    check("closed by all, it keeps what it had", size_of(re) == 3 * PG && holds(re, 10, "Mapped") && holds(re, PG - 3, "across"));
    check("made shorter and longer, the rest is zeros", ftruncate(re, 12) == 0 && ftruncate(re, 2 * PG) == 0 && holds(re, 10, "Ma") && zeros(re, 12, 2 * PG - 12));
    char *const g = map(re, 2 * PG, MAP_SHARED);
    check("a mapping outlives the name and the descriptor", g != MAP_FAILED && shm_unlink("/espix-test") == 0 && fstat(re, &st) == 0 && close(re) == 0
              && (g[PG] = 'g', g[PG] == 'g') && g[10] == 'M');
    check("the name is free again", FAILS(ENOENT, stat(TOP, &st)));
    munmap(g, 2 * PG);
}

static void holes(void)
{
    static char big[10000], back[10000];
    const int fd = open(TOP, O_CREAT | O_RDWR | O_TRUNC, 0600);
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (char)(i * 7 + i / 256);
    }
    check("a write over several pages", pwrite(fd, big, sizeof(big), 3000) == sizeof(big) && pread(fd, back, sizeof(back), 3000) == sizeof(back)
              && memcmp(big, back, sizeof(big)) == 0 && zeros(fd, 0, 3000) && size_of(fd) == 13000);
    check("one far past the end leaves a hole", puts_at(fd, 1000000, "far") && size_of(fd) == 1000003 && zeros(fd, 13000, 1000000 - 13000) && holds(fd, 1000000, "far"));
    check("reading ends with the file", pread(fd, back, 100, 1000000) == 3 && pread(fd, back, 100, 2000000) == 0);
    char *const m = map(fd, 8 * PG, MAP_SHARED);
    check("a hole can be mapped, between what was written", m != MAP_FAILED && memcmp(m + 3000, big, sizeof(big)) == 0 && m[5 * PG] == 0
              && (m[5 * PG] = 'h', holds(fd, 5 * PG, "h")));
    munmap(m, 8 * PG);
    close(fd);

    const int ap = open(TOP, O_WRONLY | O_TRUNC | O_APPEND);
    check("O_TRUNC empties it", size_of(ap) == 0);
    check("O_APPEND adds to it", write(ap, "one", 3) == 3 && write(ap, "two", 3) == 3 && size_of(ap) == 6);
    check("a write-only file is not read", FAILS(EBADF, read(ap, back, 1)));
    close(ap);
    unlink(TOP);
}

/* How many names a directory has, the dots left out. */
static int names_in(const char *dir)
{
    DIR *const d = opendir(dir);
    int n = 0;
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        n += e->d_name[0] != '.';
    }
    if (d != NULL) {
        closedir(d);
    }
    return (d != NULL) ? n : -1;
}

static void names(void)
{
    struct stat st, was;
    char buf[32];
    check("a directory", mkdir(TOP, 0755) == 0 && stat(TOP, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0755 && FAILS(EEXIST, mkdir(TOP, 0755)));
    const int a = open(TOP "/a", O_CREAT | O_RDWR, 0600);
    const int b = open(TOP "/b", O_CREAT | O_RDWR, 0600);
    puts_at(a, 0, "aaa");
    puts_at(b, 0, "bbb");
    check("lists what is in it", names_in(TOP) == 2);
    check("and is not removed with it", FAILS(ENOTEMPTY, rmdir(TOP)) && FAILS(ENOTDIR, open(TOP "/a/x", O_RDONLY)) && FAILS(ENOENT, open(TOP "/none/x", O_CREAT | O_RDWR, 0600)));
    fstat(a, &was);
    check("a rename over an open file", rename(TOP "/a", TOP "/b") == 0 && stat(TOP "/b", &st) == 0 && st.st_ino == was.st_ino && names_in(TOP) == 1);
    check("both stay what they were", holds(a, 0, "aaa") && holds(b, 0, "bbb") && puts_at(b, 3, "+") && size_of(b) == 4 && size_of(a) == 3);
    close(b);
    mkdir(TOP "/in", 0700);
    check("a directory moves with what is in it", rename(TOP "/b", TOP "/in/c") == 0 && rename(TOP "/in", TOP "/out") == 0 && holds(a, 0, "aaa")
              && stat(TOP "/out/c", &st) == 0 && st.st_ino == was.st_ino && FAILS(ENOENT, stat(TOP "/in", &st)));
    check("but not into itself", FAILS(EINVAL, rename(TOP "/out", TOP "/out/x")));
    close(a);
    check("chmod", chmod(TOP "/out/c", 0640) == 0 && stat(TOP "/out/c", &st) == 0 && st.st_mode == (S_IFREG | 0640));
    const struct timespec t[2] = { { .tv_sec = 1000000000 }, { .tv_sec = 1000000001 } };
    check("its times", utimensat(AT_FDCWD, TOP "/out/c", t, 0) == 0 && stat(TOP "/out/c", &st) == 0 && st.st_mtime == 1000000001);
    check("a link", symlink("out/c", TOP "/ln") == 0 && lstat(TOP "/ln", &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 5 && stat(TOP "/ln", &st) == 0
              && st.st_ino == was.st_ino && readlink(TOP "/ln", buf, sizeof(buf)) == 5);
    close(open("/tmp/espix-test", O_CREAT | O_WRONLY, 0600));
    check("nothing is renamed from another filesystem", FAILS(EXDEV, rename("/tmp/espix-test", TOP "/x")) && unlink("/tmp/espix-test") == 0);
    check("all of it is removed", unlink(TOP "/ln") == 0 && unlink(TOP "/out/c") == 0 && rmdir(TOP "/out") == 0 && rmdir(TOP) == 0 && FAILS(ENOENT, stat(TOP, &st)));
}

/* What the other process is told: r and w read and write its mapping, R the file, z sizes it. */
int shm_peer(const char *sock)
{
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    strncpy(to.sun_path, sock, sizeof(to.sun_path) - 1);
    const int s = socket(AF_UNIX, SOCK_STREAM, 0);
    char ch, line[80];
    union {
        struct cmsghdr h;
        char room[CMSG_SPACE(sizeof(int))];
    } c;
    struct iovec io = { &ch, 1 };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof(c) };
    if (connect(s, (struct sockaddr *)&to, sizeof(to)) != 0 || recvmsg(s, &mh, 0) != 1) {
        return 1;
    }
    int fd;
    memcpy(&fd, CMSG_DATA(&c.h), sizeof(fd));
    close(s);
    char *const m = map(fd, 2 * PG, MAP_SHARED);

    while (fgets(line, sizeof(line), stdin) != NULL && line[0] != 'q') {
        long at = 0;
        bool ok = m != MAP_FAILED, byte = false;
        ch = 0;
        (void)sscanf(line + 1, " %ld %c", &at, &ch);
        switch (line[0]) {
        case 'r': ch = m[at]; byte = true; break;
        case 'w': m[at] = ch; break;
        case 'R': ok = pread(fd, &ch, 1, at) == 1; byte = ok; break;
        case 'z': ok = ftruncate(fd, at) == 0; break;
        }
        if (byte) {
            printf("%c\n", ch);
        } else {
            printf("%s\n", ok ? "ok" : "failed");
        }
        fflush(stdout);
    }
    return 0;
}

static void nameless(void)
{
    static char name[260];
    struct stat st;
    const int before = names_in("/dev/shm");
    const int fd = memfd_create("test", MFD_CLOEXEC);
    check("memfd_create", fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0
              && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR);
    check("it is in no directory", names_in("/dev/shm") == before);
    const int more = memfd_create("test", 0);
    struct stat st2;
    check("the same name is another file", more >= 0 && fcntl(more, F_GETFD) == 0 && fstat(more, &st2) == 0 && st2.st_ino != st.st_ino);
    close(more);
    memset(name, 'n', 249);
    const int longest = memfd_create(name, 0);
    name[249] = 'n';
    check("a name is up to 249 long", longest >= 0 && FAILS(EINVAL, memfd_create(name, 0)));
    close(longest);
    check("flags that are not", FAILS(EINVAL, memfd_create("x", 0x8000)));

    ftruncate(fd, 2 * PG);
    char *const m = map(fd, 2 * PG, MAP_SHARED);
    check("it is mapped", m != MAP_FAILED);
    m[1] = 'a';

    struct sockaddr_un to = { .sun_family = AF_UNIX, .sun_path = TOP };
    unlink(TOP);
    const int l = socket(AF_UNIX, SOCK_STREAM, 0);
    s_file = TOP;
    check("a socket has a name there as well", bind(l, (struct sockaddr *)&to, sizeof(to)) == 0 && listen(l, 1) == 0 && stat(TOP, &st) == 0 && S_ISSOCK(st.st_mode));
    check("the other process starts", peer_start("shm-peer"));
    const int s = accept(l, NULL, NULL);
    union {
        struct cmsghdr h;
        char room[CMSG_SPACE(sizeof(int))];
    } c = { .h = { .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS, .cmsg_len = CMSG_LEN(sizeof(int)) } };
    memcpy(CMSG_DATA(&c.h), &fd, sizeof(fd));
    struct iovec io = { "f", 1 };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof(c) };
    check("it is given the file", sendmsg(s, &mh, 0) == 1);
    check("and maps the same memory", says("r 1", "a") && says("w 2 b", "ok") && m[2] == 'b' && holds(fd, 1, "ab"));
    check("a write() is seen there", puts_at(fd, PG, "c") && says("r 4096", "c"));
    m[3] = 'd';
    check("closed here, it goes on there", munmap(m, 2 * PG) == 0 && close(fd) == 0 && says("r 3", "d") && says("R 3", "d") && says("z 4096", "ok"));
    peer_end(0);
    close(s);
    close(l);
    check("a memfd is not there for others", unlink(TOP) == 0 && names_in("/dev/shm") == before);
}

int cmd_shm(const char *self)
{
    check_start("shm", self, TOP);
    named();
    holes();
    names();
    nameless();
    return check_end();
}

#ifdef SHM_MAIN
int main(int argc, char **argv)
{
    return (argc > 2 && strcmp(argv[1], "shm-peer") == 0) ? shm_peer(argv[2]) : cmd_shm(argv[0]);
}
#endif
