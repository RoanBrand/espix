/* picolibc's <sys/wait.h>, plus the core-dump bit Linux's status carries. */
#pragma once

#include_next <sys/wait.h>

#ifndef WCOREFLAG
#define WCOREFLAG 0x80
#endif
#ifndef WCOREDUMP
#define WCOREDUMP(status) ((status) & WCOREFLAG)
#endif
