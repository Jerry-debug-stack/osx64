#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        printf("mv [target] [destination]\nmove file\n");
        exit(1);
    }
    if (rename(argv[0], argv[1]) != 0) {
        printf("mv failed!\n");
        exit(1);
    }
    exit(0);
}
