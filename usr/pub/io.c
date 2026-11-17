#include "uio.h"
#include "uerror.h"

ssize_t u_write_all(int fd, const void *buffer, size_t count)
{
    if (count > INT64_MAX)
        return OS_ERR_TOO_LARGE;
    if (count && !buffer)
        return OS_ERR_BAD_ADDRESS;
    const char *bytes = buffer;
    size_t done = 0;

    while (done < count) {
        ssize_t written = write(fd, bytes + done, count - done);
        if (written <= 0 || (size_t)written > count - done) {
            if (done)
                return (ssize_t)done;
            return written < 0 ? written : OS_ERR_IO;
        }
        done += (size_t)written;
    }
    return (ssize_t)done;
}
