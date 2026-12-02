#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/root/a", O_RDWR);
    if (fd < 0) { printf("MMAP_RETRY_FAIL open=%d\n", errno); return 1; }
    char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { printf("MMAP_RETRY_FAIL mmap=%d\n", errno); return 1; }
    map[0] = 'Z';
    /* blkdebug fails both AHCI attempts for this data write. */
    int first = fsync(fd);
    int first_errno = errno;
    if (first == 0 || map[0] != 'Z') {
        printf("MMAP_RETRY_FAIL first=%d errno=%d byte=%d\n",
               first, first_errno, map[0]);
        return 1;
    }
    int second = fsync(fd);
    if (second != 0) {
        printf("MMAP_RETRY_FAIL second=%d errno=%d\n", second, errno);
        return 1;
    }
    if (munmap(map, 4096) != 0 || close(fd) != 0) goto fail;
    puts("MMAP_RETRY_OK");
    return 0;
fail:
    puts("MMAP_RETRY_FAIL");
    return 1;
}
