#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: umount mount-point\n");
        exit(2);
    }
    int result = umount(argv[0]);
    if (result > 0) {
        dprintf(2, "umount: %s unmounted, but device cache flush failed (%d)\n",
                argv[0], -result);
        exit(1);
    }
    if (result < 0) {
        dprintf(2, "umount: %s failed (%d)\n", argv[0], result);
        exit(1);
    }
    exit(0);
}
