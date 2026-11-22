#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("uuid_read [path]\nto read the uuid\n");
        exit(1);
    }
    char uuid[37];
    if (uuid_config(argv[0], uuid, true) != 0) {
        printf("UUID read failed\n");
        exit(1);
    }
    printf("read %s,UUID:%s\n", argv[0], uuid);
    exit(0);
}
