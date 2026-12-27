/* picolibc's <sys/wait.h>, plus waitid() and what else Linux's status and options carry. */
#pragma once

#include_next <sys/wait.h>

#include <signal.h>

#ifndef WCOREFLAG
#define WCOREFLAG 0x80
#endif
#ifndef WCOREDUMP
#define WCOREDUMP(status) ((status) & WCOREFLAG)
#endif
#ifndef WCONTINUED
#define WCONTINUED 8
#endif
#ifndef WIFCONTINUED
#define WIFCONTINUED(status) ((status) == 0xffff)
#endif
#define WSTOPPED 2
#define WEXITED  4
#define WNOWAIT  0x1000000

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { P_ALL, P_PID, P_PGID } idtype_t;

int waitid(idtype_t type, id_t id, siginfo_t *info, int options);

#ifdef __cplusplus
}
#endif
