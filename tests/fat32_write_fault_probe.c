#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/mnt/HELLO.TXT", O_WRONLY);
    if (fd < 0 || write(fd, "Z", 1) != 1) {
        puts("FAT_WRITE_SETUP_FAIL");
        return 1;
    }
    errno = 0;
    int first = fsync(fd);
    int first_errno = errno;
    if (first != -1 || first_errno != EIO) {
        printf("FAT_WRITE_FAULT_MISSED rc=%d errno=%d\n", first, first_errno);
        return 1;
    }
    puts("FAT_WRITE_FAILED");
    close(fd);
    fd = open("/bin/sh", O_RDONLY);
    char first_byte;
    if (fd < 0 || read(fd, &first_byte, 1) != 1) {
        puts("OTHER_DISK_FAIL");
        return 1;
    }
    puts("OTHER_DISK_OK");
    return 0;
}
