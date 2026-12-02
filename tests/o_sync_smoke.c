/* Standalone QEMU test: O_SYNC must retire the writeback cache before write returns. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <osx64.h>

static void fail(const char *step)
{
    printf("O_SYNC_FAIL %s\n", step);
    exit(1);
}

int main(void)
{
    if (os_sync() < 0) fail("initial-sync");
    int buffered = open("/root/fsync-smoke", O_WRONLY | O_CREAT | O_TRUNC,
                        0644);
    if (buffered < 0) fail("buffered-open");
    if (write(buffered, "fsync data\n", 11) != 11)
        fail("buffered-write");
    if (fsync(buffered) != 0) fail("fsync");
    close(buffered);

    int fd = open("/root/o-sync-smoke", O_WRONLY | O_CREAT | O_TRUNC | O_SYNC,
                  0644);
    if (fd < 0) fail("open");
    static const char data[] = "synchronous write\n";
    if (write(fd, data, sizeof(data) - 1) != (ssize_t)(sizeof(data) - 1))
        fail("write");

    int stats = open("/sys/block_cache/dirty_bytes", O_RDONLY);
    if (stats < 0) fail("stats-open");
    char text[32] = {0};
    ssize_t count = read(stats, text, sizeof(text) - 1);
    if (count <= 0 || count >= (ssize_t)sizeof(text)) fail("stats-read");
    if (strtoul(text, NULL, 10) != 0) fail("dirty-after-write");
    close(stats);
    close(fd);
    puts("O_SYNC_OK");
    return 0;
}
