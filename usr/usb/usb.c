#include "sysapi.h"
#include "uerror.h"
#include "uprintf.h"
#include "ustring.h"

static void usage(void)
{
    dprintf(2, "usage: usb scan\n"
               "       usb unplug /dev/sdX\n");
}

int main(char *argv[])
{
    if (argv && argv[0] && !strcmp(argv[0], "scan") && !argv[1]) {
        int result = usb_scan();
        if (result == 0)
            printf("USB scan complete\n");
        else
            dprintf(2, "usb: scan failed (%d)\n", result);
        exit(result == 0 ? 0 : 1);
    }
    if (argv && argv[0] && !strcmp(argv[0], "unplug") && argv[1] && !argv[2]) {
        int result = usb_unplug(argv[1]);
        if (result == 0)
            printf("USB disk safe to remove\n");
        else if (result == OS_ERR_BUSY)
            dprintf(2, "usb: disk busy; close files and unmount partitions\n");
        else if (result == OS_ERR_NOT_FOUND)
            dprintf(2, "usb: disk not found\n");
        else
            dprintf(2, "usb: detach failed (%d)\n", result);
        exit(result == 0 ? 0 : 1);
    }
    usage();
    exit(2);
}
