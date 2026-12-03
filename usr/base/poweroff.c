#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "../service/service.h"

int main(char *argv[])
{
    int force =
        argv && argv[0] && (!strcmp(argv[0], "-f") || !strcmp(argv[0], "--force")) && !argv[1];
    if (argv && argv[0] && !force) {
        dprintf(2, "usage: poweroff [-f|--force]\n");
        exit(2);
    }
    if (force)
        printf("poweroff: forcing shutdown without sync\n");
    else {
        char reply[256];
        int result = svc_request("shutdown", "", reply, sizeof(reply));
        if (result < 0 && result != OS_ERR_UNAVAILABLE) {
            if (reply[0])
                dprintf(2, "poweroff: service shutdown failed: %s", reply);
            else
                dprintf(2, "poweroff: service shutdown failed (%d)\n", result);
            exit(1);
        }
    }
    reboot(force ? REBOOT_CMD_FORCE_POWER_OFF : REBOOT_CMD_POWER_OFF);
    dprintf(2, "poweroff: failed\n");
    exit(1);
}
