#ifndef OS_POSIX_STAT_H
#define OS_POSIX_STAT_H

#include <sys/types.h>

/* First-slice fields only: unavailable identity and timestamps are omitted. */
struct stat {
    mode_t st_mode;
    off_t st_size;
    int64_t st_blksize;
};

#define S_IFMT 0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000
#define S_IFCHR 0020000
#define S_IFBLK 0060000
#define S_IFIFO 0010000
#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#define S_ISREG(mode) (((mode) & S_IFMT) == S_IFREG)
#define S_ISFIFO(mode) (((mode) & S_IFMT) == S_IFIFO)

int fstat(int fd, struct stat *result);
int stat(const char *path, struct stat *result);
int mkdir(const char *path, mode_t mode);

#endif
