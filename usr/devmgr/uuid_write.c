#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        printf("uuid_write [path] [new_uuid]\n");
        exit(1);
    }
    if (uuid_config(argv[0], argv[1], false) != 0) {
        printf("set failed\n");
        exit(1);
    }
    printf("successfully set %s,UUID:%s\n", argv[0], argv[1]);
    exit(0);
}
