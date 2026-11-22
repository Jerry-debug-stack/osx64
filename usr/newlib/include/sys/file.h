#ifndef OS_NEWLIB_SYS_FILE_H
#define OS_NEWLIB_SYS_FILE_H

#include_next <sys/file.h>

#ifndef LOCK_SH
#define LOCK_SH 0x01
#define LOCK_EX 0x02
#define LOCK_NB 0x04
#define LOCK_UN 0x08
#endif

int flock(int fd, int operation);

#endif
