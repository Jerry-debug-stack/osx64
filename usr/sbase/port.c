#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "vendor/util.h"

char *argv0;

static void output(const char *text)
{
    size_t remaining = strlen(text);
    while (remaining) {
        ssize_t count = write(2, text, remaining);
        if (count <= 0) return;
        text += count;
        remaining -= (size_t)count;
    }
}

static void output_error_number(int number)
{
    char digits[12];
    unsigned value = number < 0 ? 0U : (unsigned)number;
    unsigned count = 0;
    do {
        digits[count++] = '0' + value % 10;
        value /= 10;
    } while (value);
    while (count) {
        char digit = digits[--count];
        (void)write(2, &digit, 1);
    }
}

static void output_format(const char *format, va_list args)
{
    while (*format) {
        if (format[0] == '%' && format[1] == 's') {
            const char *value = va_arg(args, const char *);
            output(value ? value : "(null)");
            format += 2;
        } else {
            (void)write(2, format++, 1);
        }
    }
}

void eprintf(const char *format, ...)
{
    int saved_errno = errno;
    if (argv0 && strncmp(format, "usage", 5)) {
        output(argv0);
        output(": ");
    }
    va_list args;
    va_start(args, format);
    output_format(format, args);
    va_end(args);
    if (format[0] && format[strlen(format) - 1] == ':') {
        output(" errno ");
        output_error_number(saved_errno);
        output("\n");
    }
    _exit(1);
}

void weprintf(const char *format, ...)
{
    int saved_errno = errno;
    if (argv0 && strncmp(format, "usage", 5)) {
        output(argv0);
        output(": ");
    }
    va_list args;
    va_start(args, format);
    output_format(format, args);
    va_end(args);
    if (format[0] && format[strlen(format) - 1] == ':') {
        output(" errno ");
        output_error_number(saved_errno);
        output("\n");
    }
}

void *ecalloc(size_t count, size_t size)
{
    void *result = calloc(count, size);
    if (!result) eprintf("calloc: out of memory\n");
    return result;
}

void *erealloc(void *ptr, size_t size)
{
    void *result = realloc(ptr, size);
    if (!result) eprintf("realloc: out of memory\n");
    return result;
}

long long estrtonum(const char *text, long long minimum, long long maximum)
{
    const char *start = text;
    unsigned long long limit;
    unsigned long long value = 0;
    int negative = 0;
    if (*text == '+' || *text == '-') negative = *text++ == '-';
    if (!*text || minimum > maximum)
        eprintf("invalid number %s\n", start);
    limit = negative ? (unsigned long long)LLONG_MAX + 1 : LLONG_MAX;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' ||
            value > (limit - (unsigned)(*text - '0')) / 10)
            eprintf("invalid number %s\n", start);
        value = value * 10 + (unsigned)(*text - '0');
    }
    long long result = negative ?
        (value == (unsigned long long)LLONG_MAX + 1 ? LLONG_MIN : -(long long)value) :
        (long long)value;
    if (result < minimum || result > maximum)
        eprintf("number out of range %s\n", start);
    return result;
}
