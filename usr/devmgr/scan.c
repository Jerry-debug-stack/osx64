#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("scan\nscan connected USB ports\n");
        exit(1);
    }
    int result = usb_scan();
    printf(result == 0 ? "USB scan complete\n" : "USB scan timed out\n");
    exit(result == 0 ? 0 : 1);
}
