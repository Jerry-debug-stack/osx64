#ifndef OS_UPOLL_H
#define OS_UPOLL_H

#include <stdint.h>

typedef struct os_pollfd {
    int fd;
    short events;
    short revents;
} os_pollfd_t;
_Static_assert(sizeof(os_pollfd_t) == 8, "poll fd ABI layout");
_Static_assert(sizeof(os_pollfd_t) == 8, "poll fd ABI layout");

#define OS_POLLIN 0x0001
#define OS_POLLPRI 0x0002
#define OS_POLLOUT 0x0004
#define OS_POLLERR 0x0008
#define OS_POLLHUP 0x0010
#define OS_POLLNVAL 0x0020

#endif
