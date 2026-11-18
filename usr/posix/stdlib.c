#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *))
{
    const unsigned char *bytes = base;
    while (count) {
        size_t middle = count / 2;
        const void *item = bytes + middle * size;
        int relation = compare(key, item);
        if (!relation) return (void *)item;
        if (relation < 0) count = middle;
        else { bytes += (middle + 1) * size; count -= middle + 1; }
    }
    return NULL;
}

long long llabs(long long number)
{
    return number < 0 ? -number : number;
}

_Noreturn void exit(int status) { _exit(status); }
_Noreturn void abort(void) { _exit(134); }

char *strerror(int error)
{
    switch (error) {
    case EPERM: return "operation not permitted";
    case ENOENT: return "no such file or directory";
    case EINTR: return "interrupted";
    case EIO: return "I/O error";
    case EBADF: return "bad file descriptor";
    case ENOMEM: return "out of memory";
    case EACCES: return "permission denied";
    case EBUSY: return "device busy";
    case EEXIST: return "file exists";
    case ENODEV: return "no such device";
    case ENOTDIR: return "not a directory";
    case EISDIR: return "is a directory";
    case EINVAL: return "invalid argument";
    case ENOSPC: return "no space left";
    case EROFS: return "read-only file system";
    case EPIPE: return "broken pipe";
    case ERANGE: return "out of range";
    case EOVERFLOW: return "value too large";
    default: return "unknown error";
    }
}
