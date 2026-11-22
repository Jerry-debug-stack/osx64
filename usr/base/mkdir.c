#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: mkdir directory\n");
        exit(2);
    }
    if (mkdir(argv[0], 0755) != 0) {
        dprintf(2, "mkdir: cannot create '%s'\n", argv[0]);
        exit(1);
    }
    exit(0);
}
