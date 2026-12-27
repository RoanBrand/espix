/* picolibc's <sys/types.h>, plus fd_set and struct timeval, which Linux's C libraries have there. */
#pragma once

#include_next <sys/types.h>
#include <sys/select.h>
