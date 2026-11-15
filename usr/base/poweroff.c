#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"

int main(char *argv[])
{
    int force = argv && argv[0] &&
                (!strcmp(argv[0], "-f") ||
                 !strcmp(argv[0], "--force")) && !argv[1];
    if (argv && argv[0] && !force) {
        printf("usage: poweroff [-f|--force]\n");
        exit(1);
    }
    if (force)
        printf("poweroff: forcing shutdown without sync\n");
    reboot(force ? REBOOT_CMD_FORCE_POWER_OFF : REBOOT_CMD_POWER_OFF);
    printf("poweroff failed\n");
    exit(1);
}
