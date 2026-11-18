#ifndef OS_POSIX_FCNTL_H
#define OS_POSIX_FCNTL_H

#include <sys/types.h>

/* These flag values are the osx64 open ABI values. */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 00000100
#define O_EXCL 00000200
#define O_NOCTTY 00000400
#define O_TRUNC 00001000
#define O_APPEND 00002000
#define O_NONBLOCK 00004000
#define O_SYNC 00010000
#define O_DIRECTORY 00200000
#define O_NOFOLLOW 00400000
#define O_CLOEXEC 02000000

int open(const char *path, int flags, ...);

#endif
