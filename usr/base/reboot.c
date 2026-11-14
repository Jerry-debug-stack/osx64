#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("reboot\nto restart your computer\n");
        exit(1);
    }
    reboot(REBOOT_CMD_RESTART);
    printf("reboot failed\n");
    exit(1);
}
