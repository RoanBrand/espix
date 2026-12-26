/*
 * mount(), umount2() and what a mount's flags stop: testapp mounts <device> <dir> <type>, as root, with an empty directory and
 * a volume that may be written. The files it makes there go again. Nothing here is espix's, so Linux can be asked what the
 * answers are:
 *
 *   cc -DMOUNTS_MAIN -o mounts tests/app/mounts.c && ./mounts /dev/loop0 /tmp/m ext4
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "peer.h"

extern char **environ;

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

/* The user the test becomes: nobody in particular, but not root. */
#define SOMEONE 1000

static const char *s_dev, *s_dir, *s_type;

static const char *in(const char *name)
{
    static char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", s_dir, name);
    return path;
}

/* The options /proc/mounts has for a directory, with commas around them; "" when it is not one. */
static const char *options_of(const char *dir)
{
    static char out[128];
    char line[256], at[128], type[32], opts[100];
    FILE *f = fopen("/proc/mounts", "r");

    out[0] = '\0';
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (sscanf(line, "%*s %127s %31s %99s", at, type, opts) == 3 && strcmp(at, dir) == 0) {
            snprintf(out, sizeof(out), ",%s,", opts);
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return out;
}

static bool filesystem_known(const char *type)
{
    char line[64], want[34];
    bool found = false;
    FILE *f = fopen("/proc/filesystems", "r");

    snprintf(want, sizeof(want), "\t%s\n", type);
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        found = found || strcmp(line, want) == 0;
    }
    if (f != NULL) {
        fclose(f);
    }
    return found;
}

static int make(const char *name)
{
    const int fd = open(in(name), O_RDWR | O_CREAT, 0644);
    return (fd < 0) ? -1 : close(fd);
}

/* A program's exit status, or 1000 and what stopped it from starting. */
static int run(const char *path, const char *verb)
{
    char *av[] = { (char *)path, (char *)verb, (char *)s_dev, (char *)s_dir, (char *)s_type, NULL };
    pid_t pid;
    int st = 0;
    const int err = posix_spawn(&pid, path, NULL, NULL, av, environ);
    if (err != 0) {
        return 1000 + err;
    }
    return (waitpid(pid, &st, 0) == pid && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
}

static bool copy(const char *from, const char *to)
{
    char buf[4096];
    const int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n = -1;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof(buf))) > 0 && write(out, buf, n) == n) {
    }
    close(in);
    return close(out) == 0 && n == 0;
}

/* The program again, as someone who is not root: `verb` says what it is to find out. */
static int as_someone(const char *verb)
{
    if (strcmp(verb, "mounts-uid") == 0) {
        return (geteuid() == SOMEONE) ? 10 : 11;
    }
    if (setuid(SOMEONE) != 0) {
        return 2;
    }
    if (strcmp(verb, "mounts-user") == 0) {
        return FAILS(EPERM, umount(s_dir)) && FAILS(EPERM, mount(s_dev, s_dir, s_type, MS_REMOUNT, NULL)) ? 0 : 1;
    }
    return FAILS(EPERM, mount(s_dev, s_dir, s_type, MS_RDONLY, NULL)) ? 0 : 1;
}

/* Set-id bits and programs, on a filesystem that has the bits. */
static void programs(const char *self)
{
    static char prog[PATH_MAX];
    snprintf(prog, sizeof(prog), "%s", in("mounts-prog"));
    if (!copy(self, prog) || chown(prog, SOMEONE, SOMEONE) != 0 || chmod(prog, 04755) != 0) {
        check("a program can be put there", false);
        return;
    }
    check("a set-uid program runs as its owner", run(prog, "mounts-uid") == 10);
    check("and as its caller once the mount is nosuid",
          mount(s_dev, s_dir, s_type, MS_REMOUNT | MS_NOSUID, NULL) == 0 && run(prog, "mounts-uid") == 11);
    check("which its options say", strstr(options_of(s_dir), ",nosuid,") != NULL);
    check("nothing runs from a noexec one",
          mount(s_dev, s_dir, s_type, MS_REMOUNT | MS_NOEXEC, NULL) == 0 && run(prog, "mounts-uid") == 1000 + EACCES
              && FAILS(EACCES, access(prog, X_OK)));
    check("and it does again without", mount(s_dev, s_dir, s_type, MS_REMOUNT, NULL) == 0 && run(prog, "mounts-uid") == 10);
    check("the program goes again", unlink(prog) == 0);
}

int cmd_mounts(const char *self, const char *verb, const char *dev, const char *dir, const char *type)
{
    struct stat st;
    struct statvfs v;
    const bool ext = strncmp(type, "ext", 3) == 0;

    s_dev = dev, s_dir = dir, s_type = type;
    if (strcmp(verb, "mounts") != 0) {
        return as_someone(verb);
    }
    check_start("mounts", self, dir);
    if (geteuid() != 0 || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        printf("mounts: needs root and a directory\n");
        return 2;
    }
    const dev_t below = st.st_dev;

    check("the filesystem is one /proc/filesystems has", filesystem_known(type) && !filesystem_known("nosuchfs"));
    check("a device that is not there", FAILS(ENOENT, mount("/dev/nosuch", dir, type, 0, NULL)));
    check("a file that is no device", FAILS(ENOTBLK, mount("/proc/version", dir, type, 0, NULL)));
    check("a directory that is not there", FAILS(ENOENT, mount(dev, in("nosuch"), type, 0, NULL)));
    check("a filesystem there is no driver for", FAILS(ENODEV, mount(dev, dir, "nosuchfs", 0, NULL)));
    check("no filesystem named", FAILS(EINVAL, mount(dev, dir, NULL, 0, NULL)));
    check("another filesystem than it has", FAILS(EINVAL, mount(dev, dir, ext ? "vfat" : "ext4", MS_RDONLY, NULL)));
    check("an option it does not know", FAILS(EINVAL, mount(dev, dir, type, MS_RDONLY, "nosuchoption")));
    check("what is not mounted cannot be unmounted", FAILS(EINVAL, umount(dir)) && FAILS(ENOENT, umount(in("nosuch"))));
    check("or remounted", FAILS(EINVAL, mount(dev, dir, type, MS_REMOUNT, NULL)));
    check("mounting is not for everyone", run(self, "mounts-mount") == 0);

    check("mounted read-only", mount(dev, dir, type, MS_RDONLY, NULL) == 0);
    check("it is another filesystem", stat(dir, &st) == 0 && st.st_dev != below);
    check("/proc/mounts says so", strstr(options_of(dir), ",ro,") != NULL);
    check("statvfs() says so", statvfs(dir, &v) == 0 && (v.f_flag & ST_RDONLY));
    check("nothing is made on it", FAILS(EROFS, make("mounts-new")) && FAILS(EROFS, mkdir(in("mounts-dir"), 0755)));
    check("not twice at one place", FAILS(EBUSY, mount(dev, dir, type, MS_RDONLY, NULL)));
    check("unmounting is not for everyone", run(self, "mounts-user") == 0);
    check("a flag umount2() does not have", FAILS(EINVAL, umount2(dir, 0x100)));

    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    check("not unmounted while something is open", fd >= 0 && FAILS(EBUSY, umount(dir)));
    close(fd);
    check("unmounted", umount(dir) == 0 && stat(dir, &st) == 0 && st.st_dev == below && options_of(dir)[0] == '\0');

    check("mounted to write", mount(dev, dir, type, 0, NULL) == 0 && strstr(options_of(dir), ",rw,") != NULL);
    check("a file is made", make("mounts-new") == 0);
    fd = open(in("mounts-new"), O_WRONLY);
    check("not read-only while one is being written",
          fd >= 0 && FAILS(EBUSY, mount(dev, dir, type, MS_REMOUNT | MS_RDONLY, NULL)) && write(fd, "x", 1) == 1);
    close(fd);
    check("remounted read-only", mount(NULL, dir, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0);
    check("which stops changes", strstr(options_of(dir), ",ro,") != NULL && FAILS(EROFS, unlink(in("mounts-new"))));
    check("and leaves what was written", stat(in("mounts-new"), &st) == 0 && st.st_size == 1);
    check("remounted to write", mount("none", dir, NULL, MS_REMOUNT, NULL) == 0 && unlink(in("mounts-new")) == 0);
    if (ext) {
        programs(self);
    }
    check("unmounted for good", umount2(dir, 0) == 0 && FAILS(EINVAL, umount2(dir, 0)));
    return check_end();
}

#ifdef MOUNTS_MAIN
int main(int argc, char **argv)
{
    return (argc == 5) ? cmd_mounts(argv[0], argv[1], argv[2], argv[3], argv[4])
         : (argc == 4) ? cmd_mounts(argv[0], "mounts", argv[1], argv[2], argv[3]) : 2;
}
#endif
