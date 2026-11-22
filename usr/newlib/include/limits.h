#ifndef OS_NEWLIB_LIMITS_H
#define OS_NEWLIB_LIMITS_H

#include_next <limits.h>
#include <stdint.h>

#ifndef SSIZE_MAX
#define SSIZE_MAX INT64_MAX
#endif
#ifndef _POSIX_ARG_MAX
#define _POSIX_ARG_MAX 4096
#endif

#endif
#ifndef _POSIX_PATH_MAX
#define _POSIX_PATH_MAX 4096
#endif
#ifndef _POSIX_NAME_MAX
#define _POSIX_NAME_MAX 255
#endif
#ifndef _POSIX_HOST_NAME_MAX
#define _POSIX_HOST_NAME_MAX 255
#endif
