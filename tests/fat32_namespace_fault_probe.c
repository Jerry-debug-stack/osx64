#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LONG_NAME "/mnt/abcdefghijklmnopqrstuvwxyzabcdefghi"

static int check_old_file(void)
{
    int fd = open("/mnt/HELLO.TXT", O_RDONLY);
    char first;
    int ok = fd >= 0 && read(fd, &first, 1) == 1 && first == 'F';
    if (fd >= 0) close(fd);
    return ok;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    errno = 0;
    if (!strcmp(argv[1], "lfn")) {
        int fd = open(LONG_NAME, O_CREAT | O_EXCL | O_WRONLY, 0666);
        if (fd >= 0) close(fd);
        if (fd != -1 || errno != EIO) {
            puts("FAT_LFN_FAULT_MISSED");
            return 1;
        }
        puts("FAT_LFN_WRITE_FAILED");
    } else if (!strcmp(argv[1], "rename")) {
        int ret = rename("/mnt/MOVE", "/mnt/DEST/MOVE");
        if (ret != -1 || errno != EIO) {
            puts("FAT_RENAME_FAULT_MISSED");
            return 1;
        }
        puts("FAT_RENAME_WRITE_FAILED");
        int fd = open("/mnt/MOVE/INNER.TXT", O_RDONLY);
        char first;
        int old_ok = fd >= 0 && read(fd, &first, 1) == 1 && first == 'I';
        if (fd >= 0) close(fd);
        if (!old_ok || access("/mnt/DEST/MOVE", F_OK) == 0) {
            puts("FAT_RENAME_ROLLBACK_FAILED");
            return 1;
        }
        puts("FAT_RENAME_ROLLBACK_OK");
    } else {
        return 2;
    }
    errno = 0;
    if (mkdir("/mnt/LATER", 0777) != -1 || errno != EIO) {
        puts("FAT_NAMESPACE_GATE_FAILED");
        return 1;
    }
    puts("FAT_NAMESPACE_GATE_OK");
    if (!check_old_file()) {
        puts("FAT_NAMESPACE_READ_FAILED");
        return 1;
    }
    puts("FAT_NAMESPACE_READ_OK");
    return 0;
}
