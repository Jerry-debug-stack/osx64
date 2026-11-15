#include "sysapi.h"
#include "uio.h"
#include "uprintf.h"
#include "ustring.h"
#include <locale.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

int abs(int x) { return x < 0 ? -x : x; }
void abort(void) { exit(127); }
int strcoll(const char *a, const char *b) { return strcmp(a, b); }
size_t strspn(const char *s, const char *accept)
{
    size_t n = 0;
    for (; s[n]; n++)
        if (!strchr(accept, s[n]))
            break;
    return n;
}
char *strpbrk(const char *s, const char *accept)
{
    for (; *s; s++)
        if (strchr(accept, *s))
            return (char *)s;
    return 0;
}
struct lconv *localeconv(void)
{
    static struct lconv lc = {.decimal_point = ".", .thousands_sep = "", .grouping = ""};
    return &lc;
}
static int decimal(char c) { return c >= '0' && c <= '9'; }
static int hex(char c)
{
    if (decimal(c))
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
/* Exponentiation by squaring keeps decimal and hexadecimal literal parsing
 * independent of a full host libm. */
static long double pow_unsigned(long double b, unsigned n)
{
    long double r = 1;
    while (n)
    {
        if (n & 1)
            r *= b;
        b *= b;
        n >>= 1;
    }
    return r;
}
double strtod(const char *input, char **end)
{
    const char *s = input;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\v' ||
           *s == '\f')
        s++;
    int negative = 0;
    if (*s == '+' || *s == '-')
        negative = (*s++ == '-');
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        base = 16;
        s += 2;
    }
    const char *digits = s;
    long double value = 0;
    int fractional = 0, seen_dot = 0;
    while (*s)
    {
        int d = hex(*s);
        if (d >= 0 && d < base)
        {
            value = value * base + d;
            if (seen_dot)
                fractional++;
            s++;
        }
        else if (*s == '.' && !seen_dot)
        {
            seen_dot = 1;
            s++;
        }
        else
            break;
    }
    if (s == digits || (seen_dot && s == digits + 1))
    {
        if (end)
            *end = (char *)input;
        return 0;
    }
    int exp = 0, exp_negative = 0;
    if ((base == 10 && (*s == 'e' || *s == 'E')) ||
        (base == 16 && (*s == 'p' || *s == 'P')))
    {
        const char *mark = s++;
        if (*s == '+' || *s == '-')
            exp_negative = (*s++ == '-');
        if (!decimal(*s))
            s = mark;
        else
            while (decimal(*s))
            {
                if (exp < 10000)
                    exp = exp * 10 + (*s - '0');
                s++;
            }
    }
    if (end)
        *end = (char *)s;
    if (value == 0)
        return negative ? -0.0 : 0.0;
    int scale = (exp_negative ? -exp : exp) - fractional * (base == 16 ? 4 : 1);
    int limit = base == 16 ? 1100 : 400;
    if (scale > limit)
        return negative ? -__builtin_huge_val() : __builtin_huge_val();
    if (scale < -limit)
        return negative ? -0.0 : 0.0;
    long double multiplier =
        pow_unsigned(base == 16 ? 2.0L : 10.0L, (unsigned)(scale < 0 ? -scale : scale));
    value = scale < 0 ? value / multiplier : value * multiplier;
    return (double)(negative ? -value : value);
}
double floor(double x)
{
    if (x == 0 || x != x || x >= 9223372036854775808.0 || x <= -9223372036854775808.0)
        return x;
    int64_t i = (int64_t)x;
    if ((double)i > x)
        i--;
    return (double)i;
}
double frexp(double x, int *exp)
{
    union
    {
        double d;
        uint64_t u;
    } v = {.d = x};
    int e = (int)((v.u >> 52) & 0x7ff);
    if (!e)
    {
        if (x == 0)
        {
            *exp = 0;
            return x;
        }
        x *= 0x1p54;
        v.d = x;
        e = (int)((v.u >> 52) & 0x7ff) - 54;
    }
    if (e == 0x7ff)
    {
        *exp = 0;
        return x;
    }
    *exp = (int)e - 1022;
    v.u = (v.u & 0x800fffffffffffffULL) | ((uint64_t)1022 << 52);
    return v.d;
}
double ldexp(double x, int exp)
{
    if (x == 0 || x != x || x == __builtin_huge_val() || x == -__builtin_huge_val())
        return x;
    int64_t scale = exp;
    double result;
    __asm__ volatile(
        "fldl %1\n\tfildq %2\n\tfxch %%st(1)\n\tfscale\n\tfstp %%st(1)\n\tfstpl %0"
        : "=m"(result)
        : "m"(x), "m"(scale));
    return result;
}
double fmod(double x, double y)
{
    if (y == 0 || x != x || y != y || x == __builtin_huge_val() ||
        x == -__builtin_huge_val())
        return __builtin_nan("");
    if (y == __builtin_huge_val() || y == -__builtin_huge_val())
        return x;
    double result;
    __asm__ volatile("fldl %2\n\tfldl %1\n1: fprem\n\tfstsw %%ax\n\tsahf\n\tjp "
                     "1b\n\tfstpl %0\n\tfstp %%st(0)"
                     : "=m"(result)
                     : "m"(x), "m"(y)
                     : "ax", "cc");
    return result;
}
double pow(double x, double y)
{
    if (y == 0)
        return 1;
    if (x == 1)
        return 1;
    if (x != x || y != y)
        return __builtin_nan("");
    if (x == 0)
        return y < 0 ? __builtin_huge_val() : 0;
    int negative = 0;
    if (x < 0)
    {
        if (y != floor(y))
            return __builtin_nan("");
        negative = fmod(y, 2.0) != 0;
        x = -x;
    }
    double z;
    __asm__ volatile("fldl %2\n\tfldl %1\n\tfyl2x\n\tfstpl %0"
                     : "=m"(z)
                     : "m"(x), "m"(y));
    if (z > 1024)
        return negative ? -__builtin_huge_val() : __builtin_huge_val();
    if (z < -1075)
        return negative ? -0.0 : 0.0;
    int integer = (int)z;
    double frac = z - integer, result;
    __asm__ volatile("fldl %1\n\tf2xm1\n\tfld1\n\tfaddp\n\tfstpl %0"
                     : "=m"(result)
                     : "m"(frac));
    result = ldexp(result, integer);
    return negative ? -result : result;
}
/* Lua asks its core for 14 significant decimal digits. This compact formatter
 * covers that one format, without claiming correct rounding for every double. */
static int format_float(char *out, size_t cap, double x)
{
    char tmp[48];
    int n = 0;
    union
    {
        double d;
        uint64_t u;
    } v = {.d = x};
    if (v.u >> 63)
    {
        tmp[n++] = '-';
        x = -x;
    }
    if (x != x)
    {
        tmp[n++] = 'n';
        tmp[n++] = 'a';
        tmp[n++] = 'n';
    }
    else if (x == __builtin_huge_val())
    {
        tmp[n++] = 'i';
        tmp[n++] = 'n';
        tmp[n++] = 'f';
    }
    else if (x == 0)
        tmp[n++] = '0';
    else
    {
        int exponent = 0;
        long double z = x;
        while (z >= 10)
        {
            z /= 10;
            exponent++;
        }
        while (z < 1)
        {
            z *= 10;
            exponent--;
        }
        char digits[15];
        for (int i = 0; i < 15; i++)
        {
            int d = (int)z;
            if (d > 9)
                d = 9;
            digits[i] = '0' + d;
            z = (z - d) * 10;
        }
        if (digits[14] >= '5')
            for (int i = 13; i >= 0; i--)
            {
                if (digits[i] < '9')
                {
                    digits[i]++;
                    break;
                }
                digits[i] = '0';
                if (i == 0)
                {
                    digits[0] = '1';
                    exponent++;
                }
            }
        int length = 14;
        while (length > 1 && digits[length - 1] == '0')
            length--;
        if (exponent < -4 || exponent >= 14)
        {
            tmp[n++] = digits[0];
            if (length > 1)
            {
                tmp[n++] = '.';
                for (int i = 1; i < length; i++)
                    tmp[n++] = digits[i];
            }
            tmp[n++] = 'e';
            tmp[n++] = exponent < 0 ? '-' : '+';
            int e = exponent < 0 ? -exponent : exponent;
            if (e >= 100)
                tmp[n++] = '0' + e / 100;
            tmp[n++] = '0' + (e / 10) % 10;
            tmp[n++] = '0' + e % 10;
        }
        else
        {
            int dot = exponent + 1;
            if (dot <= 0)
            {
                tmp[n++] = '0';
                tmp[n++] = '.';
                for (int i = 0; i < -dot; i++)
                    tmp[n++] = '0';
            }
            for (int i = 0; i < length; i++)
            {
                if (dot > 0 && i == dot)
                    tmp[n++] = '.';
                tmp[n++] = digits[i];
            }
            for (int i = length; i < dot; i++)
                tmp[n++] = '0';
        }
    }
    if (cap)
    {
        size_t copy = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
        memcpy(out, tmp, copy);
        out[copy] = 0;
    }
    return n;
}
/* The core calls snprintf only through Lua's one-item l_sprintf macro. Keep
 * this explicit so a future Lua upgrade cannot silently misformat numbers. */
int snprintf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = 0;
    if (strcmp(fmt, "%.14g") == 0)
        n = format_float(out, cap, va_arg(ap, double));
    else if (strcmp(fmt, "%lld") == 0)
        n = (int)u_format(out, (uint32_t)cap, "%ld", va_arg(ap, long long));
    else if (strcmp(fmt, "%ld") == 0)
        n = (int)u_format(out, (uint32_t)cap, "%ld", va_arg(ap, long));
    else if (strcmp(fmt, "%p") == 0)
        n = (int)u_format(out, (uint32_t)cap, "%p",
                          (uint64_t)(uintptr_t)va_arg(ap, void *));
    else
    {
        static const char message[] = "lua: unsupported numeric format\n";
        u_write_all(2, message, sizeof(message) - 1);
        abort();
    }
    va_end(ap);
    return n;
}
