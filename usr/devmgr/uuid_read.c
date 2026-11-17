#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: uuid_read device\n");
        exit(2);
    }
    char uuid[37];
    int result = uuid_config(argv[0], uuid, true);
    if (result < 0) {
        dprintf(2, "uuid_read: %s failed (%d)\n", argv[0], result);
        exit(1);
    }
    printf("%s\n", uuid);
    exit(0);
}
