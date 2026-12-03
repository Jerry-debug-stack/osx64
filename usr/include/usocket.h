#ifndef OS_USOCKET_H
#define OS_USOCKET_H

#include <stdint.h>

#define OS_AF_INET 2
/* Reserved for a future dual-stack kernel; socket(AF_INET6) fails explicitly. */
#define OS_AF_INET6 10
#define OS_SOCK_STREAM 1
#define OS_SOCK_DGRAM 2
#define OS_IPPROTO_TCP 6
#define OS_IPPROTO_UDP 17

#define OS_SOL_SOCKET 1
#define OS_SO_REUSEADDR 2
#define OS_SO_ERROR 4
#define OS_SO_SNDTIMEO 21
#define OS_SO_RCVTIMEO 20
#define OS_IPPROTO_TCP_LEVEL 6
#define OS_TCP_NODELAY 1

#define OS_SHUT_RD 0
#define OS_SHUT_WR 1
#define OS_SHUT_RDWR 2

typedef struct os_sockaddr_in {
    uint16_t family;
    uint16_t port;    /* Network byte order in memory. */
    uint32_t address; /* Network byte order in memory. */
    uint8_t zero[8];
} os_sockaddr_in_t;

typedef struct os_timeval {
    int64_t sec;
    int64_t usec;
} os_timeval_t;

_Static_assert(sizeof(os_sockaddr_in_t) == 16, "IPv4 address ABI layout");
_Static_assert(sizeof(os_timeval_t) == 16, "socket timeval ABI layout");

_Static_assert(sizeof(os_sockaddr_in_t) == 16, "IPv4 address ABI layout");
_Static_assert(sizeof(os_timeval_t) == 16, "socket timeval ABI layout");

#endif
