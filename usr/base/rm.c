#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("rm [name]\nremove file only!!\n");
        exit(1);
    }
    if (unlink(argv[0]) != 0) {
        printf("Delete failed!\n");
        exit(1);
    }
    exit(0);
}
