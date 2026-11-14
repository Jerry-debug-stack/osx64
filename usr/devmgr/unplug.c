#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("unplug /dev/sdX\nsafely detach an unmounted USB disk\n");
        exit(1);
    }
    int result = usb_unplug(argv[0]);
    printf(result == 0 ? "USB disk safe to remove\n" :
                         "USB disk busy or detach failed\n");
    exit(result == 0 ? 0 : 1);
}
