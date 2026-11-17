#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        dprintf(2, "usage: mv source destination\n");
        exit(2);
    }
    if (rename(argv[0], argv[1]) != 0) {
        dprintf(2, "mv: cannot rename '%s' to '%s'\n", argv[0], argv[1]);
        exit(1);
    }
    exit(0);
}
