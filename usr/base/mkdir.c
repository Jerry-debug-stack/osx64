#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("mkdir [target]\nmake a dir\n");
        exit(1);
    }
    if (mkdir(argv[0], 0755) != 0) {
        printf("mkdir failed\n");
        exit(1);
    }
    exit(0);
}
