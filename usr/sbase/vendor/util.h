/* osx64 adapter for the subset of sbase utilities built here. */
#ifndef OSX64_SBASE_UTIL_H
#define OSX64_SBASE_UTIL_H

#include <stddef.h>
#include <sys/types.h>
#include "arg.h"

#define BUFSIZ 4096

extern char *argv0;
void eprintf(const char *format, ...);
void weprintf(const char *format, ...);
void *ecalloc(size_t count, size_t size);
ssize_t writeall(int fd, const void *buffer, size_t length);
int concat(int source, const char *source_name, int target,
           const char *target_name);

#endif
