#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        dprintf(2, "usage: mount device mount-point\n");
        exit(2);
    }
    int result = mount(argv[0], argv[1]);
    if (result < 0) {
        dprintf(2, "mount: %s on %s failed (%d)\n", argv[0], argv[1], result);
        exit(1);
    }
    exit(0);
}
