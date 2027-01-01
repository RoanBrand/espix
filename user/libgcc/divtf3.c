/*
 * 128-bit floating-point division, position-independent: libgcc's is not, and compiler-rt's needs a
 * 128-bit integer. Long division, one bit at a time: only sqrtl(), tanl() and the like come here.
 */
#include <stdint.h>

typedef struct {
    uint64_t hi, lo;
} u128_t;

#define FRAC_HI  ((1ull << 48) - 1)     /* of the high half: 112 bits in all, without the leading one */
#define ONE_HI   (1ull << 48)
#define EXP_MAX  0x7fff
#define BIAS     16383
#define TOP      (1ull << 63)
#define QUIET_HI ((uint64_t)EXP_MAX << 48 | 1ull << 47)

/* The chip's rounding mode and flags, which sqrtl() sets and reads. */
#ifdef __riscv
enum { NEAREST, TO_ZERO, DOWN, UP, NEAREST_AWAY };
enum { INEXACT = 1, OVERFLOW = 4, BY_ZERO = 8, INVALID = 16 };

static unsigned rounding(void)
{
    unsigned mode;
    __asm__ volatile("frrm %0" : "=r"(mode));
    return mode;
}

static void raise_flags(unsigned flags)
{
    __asm__ volatile("csrs fflags, %0" : : "r"(flags));
}
#endif

static inline int at_least(u128_t a, u128_t b)
{
    return a.hi > b.hi || (a.hi == b.hi && a.lo >= b.lo);
}

static inline u128_t less(u128_t a, u128_t b)
{
    return (u128_t){ a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo };
}

static inline u128_t twice(u128_t a)
{
    return (u128_t){ a.hi << 1 | a.lo >> 63, a.lo << 1 };
}

/* The significand with its leading one; a subnormal's is shifted up to there. */
static u128_t unpack(u128_t v, int *exp)
{
    *exp = (int)(v.hi >> 48) & EXP_MAX;
    v.hi &= FRAC_HI;
    if (*exp != 0) {
        v.hi |= ONE_HI;
        return v;
    }
    for (*exp = 1; (v.hi & ONE_HI) == 0; (*exp)--) {
        v = twice(v);
    }
    return v;
}

static u128_t divide(u128_t a, u128_t b)
{
    const uint64_t sign = (a.hi ^ b.hi) & TOP;
    int            ea, eb;

    a.hi &= ~TOP;
    b.hi &= ~TOP;
    const u128_t inf   = { (uint64_t)EXP_MAX << 48, 0 };
    const int    a_nan = at_least(a, inf) && (a.hi != inf.hi || a.lo != 0), a_zero = (a.hi | a.lo) == 0;
    const int    b_nan = at_least(b, inf) && (b.hi != inf.hi || b.lo != 0), b_zero = (b.hi | b.lo) == 0;
    const int    a_inf = !a_nan && a.hi == inf.hi, b_inf = !b_nan && b.hi == inf.hi;

    if (a_nan || b_nan || (a_zero && b_zero) || (a_inf && b_inf)) {
        if (!a_nan && !b_nan) {
            raise_flags(INVALID);
        }
        return (u128_t){ QUIET_HI, 0 };
    }
    if (a_inf || b_zero) {
        if (!a_inf) {
            raise_flags(BY_ZERO);
        }
        return (u128_t){ sign | inf.hi, 0 };
    }
    if (a_zero || b_inf) {
        return (u128_t){ sign, 0 };
    }

    a = unpack(a, &ea);
    b = unpack(b, &eb);
    int exp = ea - eb + BIAS;
    if (!at_least(a, b)) {
        a = twice(a);
        exp--;
    }

    /* 113 bits, and one more to round by; what remains says whether the quotient ends there. */
    u128_t q = { 0, 0 };
    for (int i = 0; i < 114; i++) {
        q = twice(q);
        if (at_least(a, b)) {
            a = less(a, b);
            q.lo |= 1;
        }
        a = twice(a);
    }
    unsigned       rest = (a.hi | a.lo) != 0;
    const unsigned mode = rounding(), away = mode == (sign ? DOWN : UP);

    for (; exp < 1 && (q.hi | q.lo) != 0; exp++) {      /* a subnormal result has fewer bits */
        rest |= (unsigned)q.lo & 1;
        q = (u128_t){ q.hi >> 1, q.lo >> 1 | q.hi << 63 };
    }

    const unsigned half = (unsigned)q.lo & 1;
    q = (u128_t){ q.hi >> 1, q.lo >> 1 | q.hi << 63 };
    if (half || rest) {
        raise_flags(INEXACT);
    }
    if ((mode == NEAREST) ? half && (rest || (q.lo & 1)) : (mode == NEAREST_AWAY) ? half : away && (half || rest)) {
        q.lo++;
        q.hi += q.lo == 0;
    }
    /* The leading one, and a carry out of the rounding, count up the exponent. */
    if (exp > 1) {
        q.hi += (uint64_t)(exp - 1) << 48;
    }
    if (q.hi >= inf.hi) {
        raise_flags(OVERFLOW | INEXACT);
        return (mode == NEAREST || mode == NEAREST_AWAY || away) ? (u128_t){ sign | inf.hi, 0 }
                                                                 : (u128_t){ sign | (inf.hi - 1), ~0ull };
    }
    return (u128_t){ sign | q.hi, q.lo };
}

long double __divtf3(long double a, long double b)
{
    union {
        long double f;
        struct { uint64_t lo, hi; } w;
    } x = { .f = a }, y = { .f = b };
    const u128_t q = divide((u128_t){ x.w.hi, x.w.lo }, (u128_t){ y.w.hi, y.w.lo });

    x.w.hi = q.hi;
    x.w.lo = q.lo;
    return x.f;
}
