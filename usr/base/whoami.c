#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("whoami\nreturn your username\n");
        exit(1);
    }
    printf("root\n");
    exit(0);
}
