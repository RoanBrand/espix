/*
 * A file two processes map shared: testapp mapped <file>. What one writes the other reads at once, and so do
 * read() and write(). Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -DMAPPED_MAIN -o mapped tests/app/mapped.c && ./mapped /tmp/f
 */
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "peer.h"

enum { PG = 4096, FLEN = 6000, MLEN = 2 * PG, TURNS = 500, TURN = 5000 };   /* TURN: whose it is, on the second page */

static char *map(int fd, size_t len, off_t off)
{
    return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
}

/* One byte handed back and forth, each side adding one when it is its own turn. */
static bool turns(volatile char *m, int mine)
{
    for (int i = 0; i < TURNS; i++) {
        for (long spin = 0; (m[TURN] & 1) != mine; spin++) {
            if (spin > 2000000) {
                return false;
            }
            sched_yield();
        }
        m[TURN]++;
    }
    return true;
}

/*
 * The other process: m and M map it (all, or from a page on), u unmaps, r and w read and write the mapping,
 * R and W the file, z sizes it, s syncs, t takes turns.
 */
int mapped_peer(const char *file)
{
    char line[80];
    const int fd = open(file, O_RDWR);
    char *m = MAP_FAILED;
    size_t len = 0;

    while (fgets(line, sizeof(line), stdin) != NULL) {
        long at = 0;
        char ch = 0;
        (void)sscanf(line + 1, " %ld %c", &at, &ch);
        bool ok = true, byte = false;
        switch (line[0]) {
        case 'm': len = MLEN; m = map(fd, len, 0); ok = m != MAP_FAILED; break;
        case 'M': len = PG; m = map(fd, len, at); ok = m != MAP_FAILED; break;
        case 'u': ok = munmap(m, len) == 0; break;
        case 'r': ch = m[at]; byte = true; break;
        case 'w': m[at] = ch; break;
        case 'R': ok = pread(fd, &ch, 1, at) == 1; byte = ok; break;
        case 'W': ok = pwrite(fd, &ch, 1, at) == 1; break;
        case 'z': ok = ftruncate(fd, at) == 0; break;
        case 's': ok = msync(m, len, MS_SYNC) == 0; break;
        case 't': ok = turns(m, 1); break;
        default: return 0;
        }
        if (byte) {
            printf("%c\n", ch ? ch : '0');
        } else {
            printf("%s\n", ok ? "ok" : strerror(errno));
        }
        fflush(stdout);
    }
    return 0;
}

static char file_at(int fd, off_t at)
{
    char c = '?';
    return (pread(fd, &c, 1, at) == 1) ? c : '?';
}

/* Whether the file is `want`, read through an open of its own. */
static bool holds(const char *path, const char *want, size_t len)
{
    static char got[MLEN];
    const int fd = open(path, O_RDONLY);
    const ssize_t n = read(fd, got, sizeof(got));
    close(fd);
    for (size_t i = 0; n == (ssize_t)len && i < len; i++) {
        if (got[i] != want[i]) {
            printf("mapped: byte %zu is %d, wanted %d\n", i, got[i], want[i]);
            return false;
        }
    }
    return n == (ssize_t)len;
}

int cmd_mapped(const char *self, const char *file)
{
    static char want[FLEN], some[200];
    check_start("mapped", self, file);
    memset(want, '.', sizeof(want));
    memset(some, 'n', sizeof(some));
    int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644);
    const int ro = open(file, O_RDONLY);
    if (fd < 0 || ro < 0 || write(fd, want, FLEN) != FLEN || !peer_start("mapped-peer")) {
        printf("mapped: could not start: %s\n", strerror(errno));
        return 1;
    }
    char *m = map(fd, MLEN, 0);
    if (m == MAP_FAILED) {
        printf("mapped: mmap: %s\n", strerror(errno));
        return 1;
    }

    m[0] = 'a';
    check("one page for both", says("m", "ok") && says("r 0", "a") && says("w 1 b", "ok") && m[1] == 'b');
    m[2] = 'c';
    check("each write is seen at once", says("r 2", "c") && says("w 5001 d", "ok") && m[5001] == 'd');
    m[TURN] = 0;
    tell("t");
    const bool took = turns(m, 0);
    check("a byte passed back and forth", strcmp(answer(20000), "ok") == 0 && took && m[TURN] == (char)(2 * TURNS));
    m[TURN] = 'T';
    check("read() has what either wrote", file_at(fd, 0) == 'a' && file_at(fd, 1) == 'b' && says("R 2", "c") && says("R 5001", "d"));
    check("write() reaches both", says("W 3 e", "ok") && m[3] == 'e' && pwrite(fd, "f", 1, 4) == 1 && says("r 4", "f"));
    check("over a page's end", pwrite(fd, some, sizeof(some), PG - 100) == sizeof(some) && m[PG - 101] == '.' && m[PG - 100] == 'n' &&
                               m[PG + 99] == 'n' && m[PG + 100] == '.' && says("r 4096", "n"));
    m[10] = 'g';
    check("read() into the page it reads", pread(fd, m, 100, 0) == 100 && m[10] == 'g' && says("r 10", "g"));
    check("write() from it", pwrite(fd, m, 20, PG + 1000) == 20 && m[PG + 1010] == 'g' && says("R 5106", "g"));
    check("the file grows into the page mapped", pwrite(fd, some, sizeof(some), FLEN) == sizeof(some) && m[FLEN] == 'n' && says("r 6199", "n") && m[FLEN + 200] == 0);
    check("cut and grown again, it is zero there", says("z 5900", "ok") && ftruncate(fd, FLEN) == 0 && m[5899] == '.' && m[5900] == 0 && m[FLEN] == 0 && says("r 5999", "0"));

    char *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    check("a private mapping starts as the file is", p != MAP_FAILED && p[0] == 'a' && p[10] == 'g');
    p[0] = 'P';
    m[11] = 'h';
    check("and keeps its writes to itself", m[0] == 'a' && says("r 0", "a") && file_at(fd, 0) == 'a' && p[0] == 'P' && p[11] == '.');
    check("unmapped, it leaves the file alone", munmap(p, PG) == 0 && file_at(fd, 0) == 'a');

    errno = 0;
    check("writing takes a descriptor that writes", mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    char *r = mmap(NULL, PG, PROT_READ, MAP_SHARED, ro, PG);
    check("one that reads sees every write", r != MAP_FAILED && r[0] == 'n' && says("w 4097 i", "ok") && r[1] == 'i');
#if !ESPIX_NOMMU_APP
    errno = 0;
    check("and is not made to write", mprotect(r, PG, PROT_READ | PROT_WRITE) != 0 && errno == EACCES);
#else
    check("where the other mapping has it", r == m + PG);
#endif
    check("its end is not the other's", munmap(r, PG) == 0 && m[PG + 1] == 'i' && says("r 4097", "i"));
    check("mapped from a page on", says("u", "ok") && says("M 4096", "ok") && says("r 1", "i") && says("w 2 j", "ok") && m[PG + 2] == 'j');
    check("read-only and back, it still writes", mprotect(m, PG, PROT_READ) == 0 && mprotect(m, PG, PROT_READ | PROT_WRITE) == 0);
    m[12] = 'k';
    check("as before", says("R 12", "k"));
    check("MADV_DONTNEED drops nothing of it", madvise(m, PG, MADV_DONTNEED) == 0 && m[12] == 'k' && m[0] == 'a');
#if !ESPIX_NOMMU_APP
    const pid_t child = fork();
    if (child == 0) {
        m[13] = 'l';
        _exit(m[12] != 'k');
    }
    int st = -1;
    check("a fork's child has the same pages", child > 0 && waitpid(child, &st, 0) == child && st == 0 && m[13] == 'l' && says("R 13", "l"));
#else
    errno = 0;
    check("more than the block there is refused, not copied", map(fd, 3 * PG, 0) == MAP_FAILED && errno == EINVAL);
#endif

    char to[128];
    snprintf(to, sizeof(to), "%s.moved", file);
    check("a rename changes nothing", rename(file, to) == 0 && says("w 5 m", "ok") && m[PG + 5] == 'm');
    check("a mapping outlives its descriptor", close(fd) == 0 && close(ro) == 0 && says("w 6 n", "ok") && m[PG + 6] == 'n');
    memcpy(want, m, FLEN);
    check("one is unmapped, the other still has it", says("u", "ok") && m[PG + 6] == 'n' && says("R 4102", "n"));
    check("mapped again, it is there", says("m", "ok") && says("r 4102", "n") && says("w 7 o", "ok"));
    want[7] = 'o';
    check("killed, its writes stay", WIFSIGNALED(peer_end(SIGKILL)) && m[7] == 'o');
    m[8] = want[8] = 'p';
    check("msync", msync(m, MLEN, MS_SYNC) == 0);
    m[9] = want[9] = 'q';
    check("the last mapping gone, the file has it all", munmap(m, MLEN) == 0 && holds(to, want, FLEN));

    fd = open(to, O_RDWR);
    m = map(fd, MLEN, 0);
    check("removed while mapped", m != MAP_FAILED && unlink(to) == 0 && m[7] == 'o');
    m[7] = 'r';
    check("the file goes on", file_at(fd, 7) == 'r' && munmap(m, MLEN) == 0 && file_at(fd, 7) == 'r' && file_at(fd, 9) == 'q');
    close(fd);
    return check_end();
}

#ifdef MAPPED_MAIN
int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "mapped-peer") == 0) {
        return mapped_peer(argv[2]);
    }
    return cmd_mapped(argv[0], (argc > 1) ? argv[1] : "/tmp/mapped-file");
}
#endif
