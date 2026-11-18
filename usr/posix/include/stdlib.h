#ifndef OS_POSIX_STDLIB_H
#define OS_POSIX_STDLIB_H

#include <stddef.h>

void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *ptr, size_t size);
void free(void *ptr);
void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *));
long long llabs(long long number);
_Noreturn void exit(int status);
_Noreturn void abort(void);

#endif
