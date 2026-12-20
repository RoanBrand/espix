/* picolibc's <grp.h>, plus getgrouplist(), which glibc declares there too. */
#pragma once

#include_next <grp.h>

#ifdef __cplusplus
extern "C" {
#endif

int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups);

#ifdef __cplusplus
}
#endif
