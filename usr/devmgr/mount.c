#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        printf("mount [target] [mount_point]\n");
        exit(1);
    }
    if (mount(argv[0], argv[1]) != 0) {
        printf("mount: failed\n");
        exit(1);
    }
    exit(0);
}
