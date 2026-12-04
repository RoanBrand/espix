/* Compiler helpers libc.so needs that neither libgcc nor compiler-rt builds position-independent here. */
#ifdef ESPIX_LIBC_SO
#pragma GCC visibility push(hidden)

unsigned long long __udivdi3(unsigned long long a, unsigned long long b);
unsigned long long __umoddi3(unsigned long long a, unsigned long long b);

long long __divdi3(long long a, long long b)
{
    const unsigned long long ua = (a < 0) ? -(unsigned long long)a : (unsigned long long)a;
    const unsigned long long ub = (b < 0) ? -(unsigned long long)b : (unsigned long long)b;
    const unsigned long long q = __udivdi3(ua, ub);
    return ((a < 0) != (b < 0)) ? -(long long)q : (long long)q;
}

long long __moddi3(long long a, long long b)
{
    const unsigned long long ua = (a < 0) ? -(unsigned long long)a : (unsigned long long)a;
    const unsigned long long ub = (b < 0) ? -(unsigned long long)b : (unsigned long long)b;
    const unsigned long long r = __umoddi3(ua, ub);
    return (a < 0) ? -(long long)r : (long long)r;
}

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
