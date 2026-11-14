#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("clear\nclear the screen\n");
        exit(1);
    }
    printf("\f");
    exit(0);
}
