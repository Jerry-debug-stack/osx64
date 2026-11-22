#include "sysapi.h"
#include "uprintf.h"
#include "ustring.h"

static void usage(void)
{
    printf("usage: usb scan\n"
           "       usb unplug /dev/sdX\n");
}

int main(char *argv[])
{
    if (argv && argv[0] && !strcmp(argv[0], "scan") && !argv[1]) {
        int result = usb_scan();
        printf(result == 0 ? "USB scan complete\n" : "USB scan timed out\n");
        exit(result == 0 ? 0 : 1);
    }
    if (argv && argv[0] && !strcmp(argv[0], "unplug") &&
        argv[1] && !argv[2]) {
        int result = usb_unplug(argv[1]);
        printf(result == 0 ? "USB disk safe to remove\n" :
                             "USB disk busy or detach failed\n");
        exit(result == 0 ? 0 : 1);
    }
    usage();
    exit(1);
}
