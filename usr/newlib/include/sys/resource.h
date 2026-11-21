#ifndef OS_NEWLIB_SYS_RESOURCE_H
#define OS_NEWLIB_SYS_RESOURCE_H

#include <sys/types.h>

#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2
#define NZERO        20

int getpriority(int which, id_t who);
int setpriority(int which, id_t who, int prio);

#endif
