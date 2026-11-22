#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "uio.h"

static int copy_fd(int fd)
{
    char buffer[4096];
    for (;;) {
        ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size < 0) return 1;
        if (!size) return 0;
        if (u_write_all(1, buffer, (size_t)size) != size) return 1;
    }
}

int main(char *argv[])
{
    if (!argv || !argv[0]) exit(copy_fd(0));
    int status = 0;
    for (int i = 0; argv[i]; i++) {
        int fd = open(argv[i], O_RDONLY, 0);
        if (fd < 0) {
            dprintf(2, "cat: cannot open %s\n", argv[i]);
            status = 1;
            continue;
        }
        if (copy_fd(fd)) {
            dprintf(2, "cat: read or write failed: %s\n", argv[i]);
            status = 1;
        }
        close(fd);
    }
    exit(status);
}
