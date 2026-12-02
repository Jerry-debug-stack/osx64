/* A private snapshot must see dirty file pages without waiting for sync. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/root/mmap-cache-probe", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, "new page", 8) != 8) return 1;
    char *view = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED || memcmp(view, "new page", 8)) return 2;
    view[0] = 'P';
    char actual = 0;
    if (lseek(fd, 0, SEEK_SET) != 0 || read(fd, &actual, 1) != 1 ||
        actual != 'n') return 3;
    if (munmap(view, 4096) != 0 || close(fd) != 0) return 4;
    puts("MMAP_CACHE_OK");
    return 0;
}
