#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/mnt/NEW.TXT", O_CREAT | O_WRONLY, 0666);
    if (fd < 0) {
        puts("FAT_CREATE_SETUP_FAIL");
        return 1;
    }
    errno = 0;
    int written = write(fd, "X", 1);
    int write_errno = errno;
    close(fd);
    if (written != -1 || write_errno != EIO) {
        printf("FAT_META_FAULT_MISSED rc=%d errno=%d\n",
               written, write_errno);
        return 1;
    }
    puts("FAT_META_WRITE_FAILED");
    errno = 0;
    if (mkdir("/mnt/LATER", 0777) != -1 || errno != EIO) {
        puts("FAT_META_GATE_FAILED");
        return 1;
    }
    puts("FAT_META_GATE_OK");
    fd = open("/mnt/HELLO.TXT", O_RDONLY);
    char first;
    if (fd < 0 || read(fd, &first, 1) != 1 || first != 'F') {
        puts("FAT_META_READ_FAILED");
        return 1;
    }
    puts("FAT_META_READ_OK");
    return 0;
}
