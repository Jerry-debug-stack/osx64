#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1]) {
        printf("file_info [path]\nshow status about a file\n");
        exit(1);
    }
    stat_t st;
    int fd = open(argv[0], O_RDONLY, 0);
    if (fd < 0) {
        printf("file not found:%s\n", argv[0]);
        exit(1);
    }
    if (fstat(fd, &st) != 0) {
        printf("file fstat error:%s\n", argv[0]);
        close(fd);
        exit(1);
    }
    close(fd);
    printf("file :%s\nsize:%ld\nread write unit:%ldbyte(s)\n",
           argv[0], st.file_size * st.block_size, st.block_size);
    /* fstat returns S_IF* mode bits, while getdent uses DT_* values. */
    switch (st.mode & S_IFMT) {
    case S_IFBLK:  printf("type:block device\n"); break;
    case S_IFCHR:  printf("type:character device\n"); break;
    case S_IFIFO:  printf("type:pipe or fifo\n"); break;
    case S_IFLNK:  printf("type:link\n"); break;
    case S_IFREG:  printf("regular file\n"); break;
    case S_IFSOCK: printf("socket file\n"); break;
    case S_IFDIR:  printf("directory\n"); break;
    default:       printf("type:unknown\n"); break;
    }
    exit(0);
}
