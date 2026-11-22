#ifndef OS_FCNTL_H
#define OS_FCNTL_H

#include <stdint.h>
#include "uconst.h"

#define F_DUPFD        0
#define F_GETFD        1
#define F_SETFD        2
#define F_GETFL        3
#define F_SETFL        4
#define F_GETOWN       5
#define F_SETOWN       6
#define F_GETLK        7
#define F_SETLK        8
#define F_SETLKW       9
#define F_DUPFD_CLOEXEC 14
#define FD_CLOEXEC     1

/* POSIX *at flags; values match the newlib target headers. */
#define F_OK                0
#define X_OK                1
#define W_OK                2
#define R_OK                4

#define AT_FDCWD            (-2)
#define AT_EACCESS          0x0001
#define AT_SYMLINK_NOFOLLOW 0x0002
#define AT_SYMLINK_FOLLOW   0x0004
#define AT_REMOVEDIR        0x0008
#define AT_EMPTY_PATH       0x0010


#define FCNTL_SETFL_MASK (O_APPEND | O_NONBLOCK | O_SYNC)

#define DEFAULT_FILE_MODE   (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)  /* 0644 */
#define DEFAULT_DIR_MODE    (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH) /* 0755 */

typedef struct dirent {
    uint64_t d_ino;      // inode 号
    uint16_t d_reclen;   // 记录长度
    uint8_t  d_type;     // 文件类型
    char     d_name[];   // 文件名
} dirent_t;

#endif
