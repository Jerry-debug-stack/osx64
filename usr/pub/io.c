#include "uio.h"

ssize_t u_write_all(int fd, const void *buffer, size_t count)
{
    if (count > INT64_MAX || (count && !buffer))
        return -1;
    const char *bytes = buffer;
    size_t done = 0;

    while (done < count) {
        ssize_t written = write(fd, bytes + done, count - done);
        if (written <= 0 || (size_t)written > count - done)
            return done ? (ssize_t)done : -1;
        done += (size_t)written;
    }
    return (ssize_t)done;
}
