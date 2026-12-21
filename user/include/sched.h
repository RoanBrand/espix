/* picolibc's <sched.h>, with cpu_set_t, so it declares sched_getaffinity() and sched_setaffinity(). */
#pragma once

#include <sys/cpuset.h>
#include_next <sched.h>
