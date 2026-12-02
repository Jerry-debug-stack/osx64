#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/mnt/data", O_WRONLY | O_SYNC);
    if (fd < 0) {
        printf("USB_WRITE_RETRY_FAIL open=%d\n", errno);
        return 1;
    }
    const char value = 'Z';
    if (write(fd, &value, 1) != -1 || errno != EIO) {
        printf("USB_WRITE_RETRY_FAIL first=%d\n", errno);
        close(fd);
        return 1;
    }
    puts("USB_WRITE_FAILED");
    int recovered = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (fsync(fd) == 0) {
            recovered = 1;
            break;
        }
        printf("USB_SYNC_RETRY_%d errno=%d\n", attempt + 1, errno);
    }
    if (!recovered) {
        puts("USB_WRITE_RETRY_FAIL sync");
        close(fd);
        return 1;
    }
    if (close(fd) != 0) {
        printf("USB_WRITE_RETRY_FAIL first_close=%d\n", errno);
        return 1;
    }
    fd = open("/mnt/data", O_WRONLY);
    if (fd < 0) {
        printf("USB_WRITE_RETRY_FAIL reopen=%d\n", errno);
        return 1;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        printf("USB_WRITE_RETRY_FAIL seek=%d\n", errno);
        close(fd);
        return 1;
    }
    if (write(fd, &value, 1) != 1) {
        printf("USB_WRITE_RETRY_FAIL write=%d\n", errno);
        close(fd);
        return 1;
    }
    if (fsync(fd) != 0) {
        printf("USB_WRITE_RETRY_FAIL fsync=%d\n", errno);
        close(fd);
        return 1;
    }
    if (close(fd) != 0) {
        printf("USB_WRITE_RETRY_FAIL close=%d\n", errno);
        return 1;
    }
    puts("USB_WRITE_RETRY_OK");
    return 0;
}
