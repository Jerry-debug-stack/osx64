#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("umount [target]\n");
        exit(1);
    }
    if (umount(argv[0]) != 0) {
        printf("umount: failed\n");
        exit(1);
    }
    exit(0);
}
