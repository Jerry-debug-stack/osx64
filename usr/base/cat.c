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
    char buffer[129];
    int size = read(fd, buffer, 128);
    if (size < 0) {
        printf("read failed\n");
        close(fd);
        exit(1);
    }
    if (size > 0) {
        buffer[size] = '\0';
        printf("content:\n%s\n", buffer);
    } else {
        printf("\n");
    }
    close(fd);
    exit(0);
}
