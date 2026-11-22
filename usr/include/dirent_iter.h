#ifndef OS_USER_DIRENT_ITER_H
#define OS_USER_DIRENT_ITER_H

#include <stddef.h>
#include "sysapi.h"

#define DIRENT_ITER_BUFFER_SIZE 4096

typedef struct dirent_iter {
    int fd;
    int error;
    int bytes;
    int offset;
    _Alignas(dirent_t) char buffer[DIRENT_ITER_BUFFER_SIZE];
} dirent_iter_t;

void dirent_iter_init(dirent_iter_t *iter, int fd);
dirent_t *dirent_iter_next(dirent_iter_t *iter);

#endif
