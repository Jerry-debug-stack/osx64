#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"

static int write_all(int fd, const char *buffer, size_t length)
{
    while (length) {
        ssize_t n = write(fd, buffer, length);
        if (n <= 0)
            return -1;
        buffer += n;
        length -= (size_t)n;
    }
    return 0;
}

int main(char *argv[])
{
    int follow = argv && argv[0] && !strcmp(argv[0], "-w") && !argv[1];
    if (argv && argv[0] && !follow) {
        dprintf(2, "usage: dmesg [-w]\n");
        exit(2);
    }
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK, 0);
    if (fd < 0) {
        dprintf(2, "dmesg: cannot open /dev/kmsg (%d)\n", fd);
        exit(1);
    }
    char buffer[1024];
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n > 0) {
            if (write_all(1, buffer, (size_t)n))
                break;
            continue;
        }
        if (n != OS_ERR_AGAIN) {
            if (n < 0)
                dprintf(2, "dmesg: read failed (%d)\n", (int)n);
            break;
        }
        if (!follow) {
            close(fd);
            exit(0);
        }
        os_pollfd_t event = {.fd = fd, .events = OS_POLLIN};
        if (os_poll(&event, 1, -1) < 0)
            break;
    }
    close(fd);
    exit(1);
}
