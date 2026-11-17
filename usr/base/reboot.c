#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "../service/service.h"

int main(char *argv[])
{
    int force = argv && argv[0] &&
                (!strcmp(argv[0], "-f") ||
                 !strcmp(argv[0], "--force")) && !argv[1];
    if (argv && argv[0] && !force) {
        printf("usage: reboot [-f|--force]\n");
        exit(1);
    }
    if (force)
        printf("reboot: forcing restart without sync\n");
    else {
        char reply[256];
        int result = svc_request("shutdown", "", reply, sizeof(reply));
        if (result < 0 && result != OS_ERR_UNAVAILABLE) {
            if (reply[0]) dprintf(2, "reboot: service shutdown failed: %s", reply);
            else dprintf(2, "reboot: service shutdown failed (%d)\n", result);
            exit(1);
        }
    }
    reboot(force ? REBOOT_CMD_FORCE_RESTART : REBOOT_CMD_RESTART);
    printf("reboot failed\n");
    exit(1);
}
