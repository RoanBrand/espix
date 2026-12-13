/*
 * The 64-bit division helpers, in C and position-independent.
 *
 * On rv32 gcc turns a 64-bit division into __udivdi3/__umoddi3 (or
 * __divdi3/__moddi3), and libgcc answers those with __udivmoddi4. Both the
 * toolchain's libgcc and esp-clang's compiler-rt build their __udivmoddi4
 * with absolute (R_RISCV_HI20/LO12) relocations, which a shared object cannot
 * carry, so tools/build-libc.sh drops those objects -- and nothing is left.
 * The first library to divide a 64-bit value linked with the symbol undefined:
 * SDL2's software blitters and its 64-bit integer printing.
 *
 * So the helper is written once, here, compiled -fPIC into libgcc-pic.a and
 * carried by every shared object that needs it, as libgcc's own would be.
 * The loop keeps a bit mask rather than shifting n, so it needs no other
 * compiler helper: 64-bit and/or/shift-by-one/subtract/compare all inline on
 * rv32.
 */
#include <stddef.h>    /* NULL */
#include <stdint.h>

uint64_t __udivmoddi4(uint64_t n, uint64_t d, uint64_t *rem);

/*
 * n / d, remainder through rem (may be NULL).
 *
 * d == 0 is undefined in libgcc, as it is in C; returning 0 rather than
 * trapping keeps a bug in a caller from looking like a hardware fault.
 */
uint64_t __udivmoddi4(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (d == 0) {
        if (rem != NULL) {
            *rem = n;
        }
        return 0;
    }
    if ((n >> 32) == 0 && (d >> 32) == 0) {     /* both fit: rv32's own divu and remu */
        if (rem != NULL) {
            *rem = (uint32_t)n % (uint32_t)d;
        }
        return (uint32_t)n / (uint32_t)d;
    }

    uint64_t q = 0;
    uint64_t r = 0;

    for (uint64_t mask = (uint64_t)1 << 63; mask != 0; mask >>= 1) {
        r = (r << 1) | ((n & mask) != 0);
        if (r >= d) {
            r -= d;
            q |= mask;
        }
    }

    if (rem != NULL) {
        *rem = r;
    }
    return q;
}

uint64_t __udivdi3(uint64_t n, uint64_t d)
{
    return __udivmoddi4(n, d, NULL);
}

uint64_t __umoddi3(uint64_t n, uint64_t d)
{
    uint64_t r;

    (void)__udivmoddi4(n, d, &r);
    return r;
}

/* The sign of a two's complement value as a magnitude, without negating
 * INT64_MIN (which overflows). */
static uint64_t magnitude(int64_t v)
{
    return (v < 0) ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
}

int64_t __divdi3(int64_t n, int64_t d)
{
    const uint64_t q = __udivmoddi4(magnitude(n), magnitude(d), NULL);

    return ((n < 0) != (d < 0)) ? (int64_t)((uint64_t)0 - q) : (int64_t)q;
}

/* The remainder takes the dividend's sign, as C's % does. */
int64_t __moddi3(int64_t n, int64_t d)
{
    uint64_t r;

    (void)__udivmoddi4(magnitude(n), magnitude(d), &r);
    return (n < 0) ? (int64_t)((uint64_t)0 - r) : (int64_t)r;
}