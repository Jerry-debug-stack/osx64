#ifndef OS_OS_TIMER_H
#define OS_OS_TIMER_H

#include <stdint.h>
#include <stdbool.h>
#include "lib/my_list.h"
#include "lib/timer_types.h"

#define POSIX_TIMER_MAX 16

#define OS_CLOCK_REALTIME 1
#define OS_CLOCK_MONOTONIC 4
#define OS_TIMER_ABSTIME 4
#define OS_SIGEV_NONE 1
#define OS_SIGEV_SIGNAL 2
#define OS_SIGEV_THREAD 3

struct pcb;

typedef struct posix_timer {
    bool used;
    bool armed;
    uint32_t generation;
    int signo; /* 0 for SIGEV_NONE */
    int clockid;
    uint64_t interval_ns;
    uint64_t next_deadline_ns;
    uint64_t overrun;
    timer_t timer;
    struct pcb *task;
    list_head_t expired_item;
} posix_timer_t;

/* Raw kernel/user ABI.  Keep in sync with usr/include/sysapi.h. */
typedef struct os_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} os_timespec_t;

typedef struct os_itimerspec {
    os_timespec_t it_value;
    os_timespec_t it_interval;
} os_itimerspec_t;

typedef struct os_itimerval {
    int64_t it_value_sec;
    int64_t it_value_usec;
    int64_t it_interval_sec;
    int64_t it_interval_usec;
} os_itimerval_t;

_Static_assert(sizeof(os_timespec_t) == 16, "clock ABI timespec layout");
_Static_assert(sizeof(os_itimerspec_t) == 32, "clock ABI itimerspec layout");
_Static_assert(sizeof(os_itimerval_t) == 32, "clock ABI itimerval layout");

void posix_timers_init(struct pcb *task);
void posix_timers_discard(struct pcb *task);

int sys_timer_create(int clockid, int notify, int signo, uint64_t *timerid);
int sys_timer_settime(uint64_t timerid, int flags, const os_itimerspec_t *new_value,
                      os_itimerspec_t *old_value);
int sys_timer_gettime(uint64_t timerid, os_itimerspec_t *value);
int sys_timer_delete(uint64_t timerid);
int sys_timer_getoverrun(uint64_t timerid);
int sys_setitimer(int which, const os_itimerval_t *new_value, os_itimerval_t *old_value);
int sys_getitimer(int which, os_itimerval_t *value);

#endif
