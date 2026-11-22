#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("rmdir [target]\nremove a dir\n");
        exit(1);
    }
    if (rmdir(argv[0]) != 0) {
        printf("rmdir failed\n");
        exit(1);
    }
    exit(0);
}
