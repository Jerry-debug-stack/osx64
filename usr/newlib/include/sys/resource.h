#ifndef OS_NEWLIB_SYS_RESOURCE_H
#define OS_NEWLIB_SYS_RESOURCE_H

#include <sys/types.h>
#include_next <sys/resource.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2
#define NZERO        20

#ifndef _RLIM_T_DECLARED
typedef unsigned long rlim_t;
#define _RLIM_T_DECLARED 1
#endif

struct rlimit {
    rlim_t rlim_cur;
    rlim_t rlim_max;
};

#define RLIM_INFINITY (~(rlim_t)0)

#define RLIMIT_CPU       0
#define RLIMIT_FSIZE     1
#define RLIMIT_DATA      2
#define RLIMIT_STACK     3
#define RLIMIT_CORE      4
#define RLIMIT_RSS       5
#define RLIMIT_NPROC     6
#define RLIMIT_NOFILE    7
#define RLIMIT_MEMLOCK   8
#define RLIMIT_AS        9
#define RLIMIT_LOCKS     10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE  12
#define RLIMIT_NICE      13
#define RLIMIT_RTPRIO    14
#define RLIMIT_RTTIME    15
#define RLIMIT_NLIMITS   16

int getrlimit(int resource, struct rlimit *rlim);
int setrlimit(int resource, const struct rlimit *rlim);
int getpriority(int which, id_t who);
int setpriority(int which, id_t who, int prio);
int getrusage(int who, struct rusage *usage);

#ifdef __cplusplus
}
#endif

#endif
