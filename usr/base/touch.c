#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: touch file\n");
        exit(2);
    }
    int fd = open(argv[0], O_CREAT, 0755);
    if (fd < 0) {
        dprintf(2, "touch: cannot open or create '%s'\n", argv[0]);
        exit(1);
    }
    if (close(fd) != 0) {
        dprintf(2, "touch: cannot close '%s'\n", argv[0]);
        exit(1);
    }
    exit(0);
}
