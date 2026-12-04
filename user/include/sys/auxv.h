/* The auxiliary vector the kernel starts a process with, as on Linux. */
#pragma once
#include <elf.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The entry of that type, or 0 with errno ENOENT. */
unsigned long getauxval(unsigned long type);

#ifdef __cplusplus
}
#endif
