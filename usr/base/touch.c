#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("touch [name]\ncreate a file\n");
        exit(1);
    }
    int fd = open(argv[0], O_CREAT, 0755);
    if (fd < 0) {
        printf("Create failed and doesn't exist\n");
        exit(1);
    }
    close(fd);
    exit(0);
}
