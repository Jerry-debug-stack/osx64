#ifndef OS_NEWLIB_FCNTL_H
#define OS_NEWLIB_FCNTL_H

#include_next <fcntl.h>

#ifndef AT_FDCWD
#define AT_FDCWD            (-2)
#endif
#ifndef AT_EACCESS
#define AT_EACCESS          0x0001
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x0002
#endif
#ifndef AT_SYMLINK_FOLLOW
#define AT_SYMLINK_FOLLOW   0x0004
#endif
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR        0x0008
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH       0x0010
#endif

int openat(int dirfd, const char *path, int flags, ...);

#endif
