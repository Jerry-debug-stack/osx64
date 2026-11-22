#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("sync\nwrite back filesystems and flush device caches\n");
        exit(1);
    }
    if (sync() < 0) {
        dprintf(2, "sync: writeback failed\n");
        exit(1);
    }
    exit(0);
}
