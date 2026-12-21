/* cpu_set_t and its macros, as glibc has them; picolibc's <sched.h> declares the affinity calls once this is in. */
#ifndef _SYS_CPUSET_H_
#define _SYS_CPUSET_H_

#include <stddef.h>

#define CPU_SETSIZE 32
#define __CPU_BITS  (8 * sizeof(unsigned long))

typedef struct {
    unsigned long __bits[CPU_SETSIZE / __CPU_BITS];
} cpu_set_t;

#define CPU_ZERO(set)        __builtin_memset((set), 0, sizeof(cpu_set_t))
#define CPU_SET(cpu, set)    ((cpu) < CPU_SETSIZE ? ((set)->__bits[(cpu) / __CPU_BITS] |= 1UL << ((cpu) % __CPU_BITS)) : 0)
#define CPU_CLR(cpu, set)    ((cpu) < CPU_SETSIZE ? ((set)->__bits[(cpu) / __CPU_BITS] &= ~(1UL << ((cpu) % __CPU_BITS))) : 0)
#define CPU_ISSET(cpu, set)  ((cpu) < CPU_SETSIZE && ((set)->__bits[(cpu) / __CPU_BITS] >> ((cpu) % __CPU_BITS) & 1))
#define CPU_COUNT(set)       __builtin_popcountl((set)->__bits[0])
#define CPU_EQUAL(a, b)      ((a)->__bits[0] == (b)->__bits[0])

#endif
