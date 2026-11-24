#ifndef _SYS_DIRENT_H
#define _SYS_DIRENT_H

#include <stdint.h>
#include <sys/types.h>

struct dirent {
    uint64_t d_ino;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

typedef struct __dirstream {
    int dd_fd;
    int dd_loc;
    int dd_size;
    int dd_seek;
    char *dd_buf;
    int dd_len;
} DIR;

#define __dirfd(dirp) ((dirp)->dd_fd)

#define DT_UNKNOWN 0
#define DT_REG     1
#define DT_DIR     2
#define DT_CHR     3
#define DT_BLK     4
#define DT_FIFO    5
#define DT_SOCK    6
#define DT_LNK     7

#endif
