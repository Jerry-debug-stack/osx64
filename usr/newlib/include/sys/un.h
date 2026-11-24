#ifndef OS_NEWLIB_SYS_UN_H
#define OS_NEWLIB_SYS_UN_H

#include <sys/socket.h>

/* Compile-time ABI shape only; the kernel does not implement AF_UNIX. */
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#ifndef PF_UNIX
#define PF_UNIX AF_UNIX
#endif

struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};

#endif
