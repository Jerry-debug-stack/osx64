#include "dirent_iter.h"

void dirent_iter_init(dirent_iter_t *iter, int fd)
{
    iter->fd = fd;
    iter->error = 0;
    iter->bytes = 0;
    iter->offset = 0;
}

dirent_t *dirent_iter_next(dirent_iter_t *iter)
{
    for (;;) {
        if (iter->offset < iter->bytes) {
            dirent_t *entry = (dirent_t *)(iter->buffer + iter->offset);
            if (entry->d_reclen < sizeof(*entry) + 1 ||
                iter->offset + entry->d_reclen > (size_t)iter->bytes) {
                iter->error = OS_ERR_BAD_FORMAT;
                return NULL;
            }
            iter->offset += entry->d_reclen;
            return entry;
        }
        int bytes = getdents(iter->fd, iter->buffer, sizeof(iter->buffer));
        if (bytes < 0) {
            iter->error = bytes;
            return NULL;
        }
        if (bytes == 0)
            return NULL;
        iter->bytes = bytes;
        iter->offset = 0;
    }
}
