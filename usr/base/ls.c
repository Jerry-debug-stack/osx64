#include "sysapi.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"

/* The ELF entry is main itself; there is no runtime caller to return to. */
int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("ls\nto show what's in the dir\n");
        exit(1);
    }

    char path[256];
    if (getcwd(path, sizeof(path)) < 0) {
        printf("not able to open work folder\n");
        exit(1);
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        printf("not able to open work folder\n");
        exit(1);
    }
    dirent_t *dir = malloc(4096);
    if (!dir) {
        close(fd);
        exit(1);
    }
    while (getdent(fd, dir, 4096) == 0) {
        if (dir->d_type == DT_DIR)
            printf("%s/ ", dir->d_name);
        else
            printf("%s ", dir->d_name);
    }
    printf("\n");
    free(dir);
    close(fd);
    exit(0);
}
