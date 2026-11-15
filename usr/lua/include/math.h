#ifndef OSX64_LUA_MATH_H
#define OSX64_LUA_MATH_H

/* Lua's core needs these operations in addition to the small user math.h.
 * They are linked only into the Lua executable by usr/lua/Makefile. */
#include "../../include/math.h"

#define HUGE_VAL (__builtin_huge_val())

double floor(double x);
double fmod(double x, double y);
double frexp(double x, int *exponent);
double ldexp(double x, int exponent);
double pow(double x, double y);

static inline double fabs(double x)
{
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    bits &= 0x7fffffffffffffffULL;
    memcpy(&x, &bits, sizeof(x));
    return x;
}

#endif
