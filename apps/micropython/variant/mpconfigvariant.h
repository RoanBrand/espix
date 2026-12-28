/* MicroPython on espix: upstream's standard Unix build, with what a board of its size wants different. */

#define MICROPY_CONFIG_ROM_LEVEL (MICROPY_CONFIG_ROM_LEVEL_EXTRA_FEATURES)
#include "variants/mpconfigvariant_common.h"

#if defined(__xtensa__)
/* Upstream's own exception handling is for the call0 ABI of the ESP8266. */
#define MICROPY_NLR_SETJMP (1)
#endif

#if defined(__riscv)
// Upstream does this for __linux__: what the native emitter wrote can be run.
#define MP_HAL_CLEAN_DCACHE(fun, len) __builtin___clear_cache((void *)(fun), (char *)(fun) + (len))
#endif
