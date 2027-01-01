/*
 * long double maths on the S31, where a long double has 128 bits: with double's precision, as musl has it
 * for that format. picolibc's own would make libc.so 80 KB larger. What is exact (floorl(), fmodl()) is picolibc's.
 */
#if __LDBL_MANT_DIG__ == 113
#define _GNU_SOURCE
#include <math.h>

#define ONE(f) long double f##l(long double x) { return f((double)x); }
#define TWO(f) long double f##l(long double x, long double y) { return f((double)x, (double)y); }

ONE(acos)
ONE(acosh)
ONE(asin)
ONE(asinh)
ONE(atan)
ONE(atanh)
ONE(cbrt)
ONE(cos)
ONE(cosh)
ONE(erf)
ONE(erfc)
ONE(exp)
ONE(exp2)
ONE(expm1)
ONE(lgamma)
ONE(log)
ONE(log10)
ONE(log1p)
ONE(log2)
ONE(sin)
ONE(sinh)
ONE(tan)
ONE(tanh)
ONE(tgamma)
TWO(atan2)
TWO(pow)

void sincosl(long double x, long double *s, long double *c)
{
    *s = sinl(x);
    *c = cosl(x);
}
#endif
