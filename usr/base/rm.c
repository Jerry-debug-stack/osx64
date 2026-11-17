#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: rm file\n");
        exit(2);
    }
    if (unlink(argv[0]) != 0) {
        dprintf(2, "rm: cannot remove '%s'\n", argv[0]);
        exit(1);
    }
    exit(0);
}
