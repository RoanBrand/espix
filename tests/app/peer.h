/*
 * For the tests of what two processes do to one file (locks.c, mapped.c): checks, counted, and the other process,
 * which is this program again, told what to do a line at a time. Nothing here is espix's.
 */
#pragma once

#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *s_name, *s_self, *s_file;
static int s_done, s_bad;
static struct {
    pid_t pid;
    int   to, from;
} s_peer;

static void check_start(const char *name, const char *self, const char *file)
{
    s_name = name;
    s_self = self;
    s_file = file;
}

static void check(const char *what, bool ok)
{
    s_done++;
    if (!ok) {
        s_bad++;
        printf("%s: not as Linux: %s\n", s_name, what);
    }
}

/* The last line, and the exit status. */
static int check_end(void)
{
    printf("%s: %d of %d as Linux\n", s_name, s_done - s_bad, s_done);
    return s_bad != 0;
}

/* The program again as `<self> verb <file>`, on a pipe each way. */
static bool peer_start(const char *verb)
{
    int to[2], from[2];
    char *av[] = { (char *)s_self, (char *)verb, (char *)s_file, NULL };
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
        printf("%s: %s: \"%s\", wanted \"%s\"\n", s_name, cmd, got, want);
        return false;
    }
    return true;
}
