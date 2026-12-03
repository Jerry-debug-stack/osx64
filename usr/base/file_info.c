#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: file_info path\n");
        exit(2);
    }
    stat_t st;
    int fd = open(argv[0], O_RDONLY, 0);
    if (fd < 0) {
        dprintf(2, "file_info: cannot open '%s'\n", argv[0]);
        exit(1);
    }
    if (fstat(fd, &st) != 0) {
        dprintf(2, "file_info: cannot stat '%s'\n", argv[0]);
        close(fd);
        exit(1);
    }
    if (close(fd) != 0) {
        dprintf(2, "file_info: cannot close '%s'\n", argv[0]);
        exit(1);
    }
    uint64_t bytes = st.file_size;
    if (st.block_size > 1) {
        if (bytes > UINT64_MAX / st.block_size) {
            dprintf(2, "file_info: size overflow for '%s'\n", argv[0]);
            exit(1);
        }
        bytes *= st.block_size;
    }
    printf("file: %s\nsize: %lu bytes\nread/write unit: %lu bytes\n", argv[0], bytes,
           st.block_size);
    /* fstat returns S_IF* mode bits, while getdents uses DT_* values. */
    switch (st.mode & S_IFMT) {
        case S_IFBLK:
            printf("type:block device\n");
            break;
        case S_IFCHR:
            printf("type:character device\n");
            break;
        case S_IFIFO:
            printf("type:pipe or fifo\n");
            break;
        case S_IFLNK:
            printf("type:link\n");
            break;
        case S_IFREG:
            printf("regular file\n");
            break;
        case S_IFSOCK:
            printf("socket file\n");
            break;
        case S_IFDIR:
            printf("directory\n");
            break;
        default:
            printf("type:unknown\n");
            break;
    }
    exit(0);
}
