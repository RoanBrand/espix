/* picolibc's <stdlib.h>, plus clearenv(), which glibc and the BSDs have. */
#pragma once

#include_next <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

int clearenv(void);

#ifdef __cplusplus
}
#endif
