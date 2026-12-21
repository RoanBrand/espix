/* picolibc's <paths.h>, plus the terminal and the other names Linux's has. */
#pragma once

#include_next <paths.h>

#ifndef _PATH_TTY
#define _PATH_TTY     "/dev/tty"
#endif
#ifndef _PATH_CONSOLE
#define _PATH_CONSOLE "/dev/console"
#endif
#ifndef _PATH_TMP
#define _PATH_TMP     "/tmp/"
#endif
#ifndef _PATH_VARTMP
#define _PATH_VARTMP  "/var/tmp/"
#endif
#ifndef _PATH_MOUNTED
#define _PATH_MOUNTED "/proc/mounts"
#endif
