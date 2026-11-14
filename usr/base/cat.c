#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

/* The ELF entry is main itself; there is no runtime caller to return to. */
int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("cat [name]\nshow file info\n");
        exit(1);
    }
    int fd = open(argv[0], O_RDONLY, 0);
    if (fd < 0) {
        printf("Open failed\n");
        exit(1);
    }
    char buffer[512];
    int has_content = 0;
    for (;;) {
        ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size < 0) {
            printf("read failed\n");
            close(fd);
            exit(1);
        }
        if (size == 0)
            break;
        if (!has_content) {
            printf("content:\n");
            has_content = 1;
        }
        for (ssize_t sent = 0; sent < size;) {
            ssize_t written = write(1, buffer + sent, (size_t)(size - sent));
            if (written <= 0) {
                printf("write failed\n");
                close(fd);
                exit(1);
            }
            sent += written;
        }
    }
    printf("\n");
    close(fd);
    exit(0);
}
