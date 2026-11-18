/* osx64 adapter for the subset of sbase utilities built here. */
#ifndef OSX64_SBASE_UTIL_H
#define OSX64_SBASE_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <sys/types.h>
#include "arg.h"

#define MIN(x, y) ((x) < (y) ? (x) : (y))
#define UTF8_POINT(c) (((c) & 0xc0) != 0x80)

extern char *argv0;
void eprintf(const char *format, ...);
void weprintf(const char *format, ...);
void *ecalloc(size_t count, size_t size);
void *erealloc(void *ptr, size_t size);
long long estrtonum(const char *text, long long minimum, long long maximum);
int fshut(FILE *stream, const char *name);
void putword(FILE *stream, const char *word);
ssize_t writeall(int fd, const void *buffer, size_t length);
int concat(int source, const char *source_name, int target,
           const char *target_name);

#endif
