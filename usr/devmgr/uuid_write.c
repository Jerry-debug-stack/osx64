#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        dprintf(2, "usage: uuid_write device UUID\n");
        exit(2);
    }
    int result = uuid_config(argv[0], argv[1], false);
    if (result < 0) {
        dprintf(2, "uuid_write: %s failed (%d)\n", argv[0], result);
        exit(1);
    }
    printf("%s\n", argv[1]);
    exit(0);
}
