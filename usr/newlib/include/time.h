#ifndef OS_NEWLIB_TIME_H
#define OS_NEWLIB_TIME_H

#include_next <time.h>

/*
 * newlib hides the POSIX clock declarations unless the caller defines
 * feature-test macros.  The compatibility layer provides the declarations
 * and the two clock IDs osx64 actually implements, without forcing those
 * macros onto every program.
 */
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 1
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#endif
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif

int clock_gettime(clockid_t clock_id, struct timespec *tp);
int clock_nanosleep(clockid_t clock_id, int flags,
                    const struct timespec *request,
                    struct timespec *remaining);
int clock_getres(clockid_t clock_id, struct timespec *res);
int clock_settime(clockid_t clock_id, const struct timespec *tp);
int nanosleep(const struct timespec *request, struct timespec *remaining);
char *strptime(const char *__restrict s, const char *__restrict format,
               struct tm *__restrict tm);

#endif
