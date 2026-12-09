/*
 * Compiler helpers libc.so needs that neither libgcc nor compiler-rt builds
 * position-independent here. The 64-bit division helpers are not among them any
 * more: they live in user/libgcc/divdi3.c, in libgcc-pic.a, so that a shared
 * object that divides a 64-bit value carries them itself rather than binding to
 * libc.so for them.
 */
#ifdef ESPIX_LIBC_SO
#pragma GCC visibility push(hidden)

int __ffssi2(int x)
{
    const unsigned u = (unsigned)x;
    return (u == 0) ? 0 : 32 - __builtin_clz(u & -u);
}

int __ffsdi2(long long x)
{
    const unsigned lo = (unsigned)x, hi = (unsigned)((unsigned long long)x >> 32);
    return (lo != 0) ? __ffssi2((int)lo) : (hi != 0) ? 32 + __ffssi2((int)hi) : 0;
}

#pragma GCC visibility pop
#endif
