#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("poweroff\nto power off your computer\n");
        exit(1);
    }
    reboot(REBOOT_CMD_POWER_OFF);
    printf("poweroff failed\n");
    exit(1);
}
