/* Forced into every BusyBox file: picolibc's stdlib.h declares newlib's three-argument itoa and utoa, BusyBox has its own. */
#pragma once

#ifndef __ASSEMBLER__
#define itoa __picolibc_itoa
#define utoa __picolibc_utoa
#include <stdlib.h>
#undef itoa
#undef utoa
#endif
