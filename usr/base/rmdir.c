#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: rmdir directory\n");
        exit(2);
    }
    if (rmdir(argv[0]) != 0) {
        dprintf(2, "rmdir: cannot remove '%s'\n", argv[0]);
        exit(1);
    }
    exit(0);
}
