#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define CHECK(x) do { if (!(x)) { \
    printf("SHARED_FAIL line=%d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

int main(void)
{
    const char *path = "/root/shared-map-test";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    /* The eager page-pin table must reject impossible spans before its
     * byte count is narrowed to kmalloc's 32-bit argument. */
    CHECK(mmap(NULL, 1ULL << 40, PROT_READ | PROT_WRITE,
               MAP_SHARED, fd, 0) == MAP_FAILED && errno == ENOMEM);
    CHECK(lseek(fd, 3 * PAGE - 1, SEEK_SET) == 3 * PAGE - 1);
    CHECK(write(fd, "e", 1) == 1);
    char *map = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    char *alias = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);
    CHECK(alias != MAP_FAILED);
    map[0] = 'A';
    CHECK(alias[0] == 'A');
    map[2 * PAGE] = 'C';
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    char got = 0;
    CHECK(read(fd, &got, 1) == 1 && got == 'A');
    int child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        if (map[0] != 'A' || map[2 * PAGE] != 'C') _exit(2);
        map[0] = 'B';
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(map[0] == 'B');
    CHECK(alias[0] == 'B');
    CHECK(munmap(alias, PAGE) == 0);
    CHECK(munmap(map + PAGE, PAGE) == 0);
    CHECK(map[0] == 'B' && map[2 * PAGE] == 'C');
    CHECK(fsync(fd) == 0);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, &got, 1) == 1 && got == 'B');
    CHECK(munmap(map, PAGE) == 0);
    CHECK(munmap(map + 2 * PAGE, PAGE) == 0);
    close(fd);

    fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    map = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE,
               MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(ftruncate(fd, 10) == 0);
    CHECK(map[0] == 'B' && map[100] == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        volatile char beyond = map[PAGE];
        (void)beyond;
        _exit(88);
    }
    CHECK(waitpid(child, &status, 0) == child &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    map[100] = 'Q'; /* Outside EOF: never expose this on later growth. */
    CHECK(ftruncate(fd, 128) == 0);
    CHECK(map[100] == 0);
    int src = open("/root/shared-copy-source", O_RDWR | O_CREAT | O_TRUNC,
                   0644);
    CHECK(src >= 0 && write(src, "xy", 2) == 2);
    CHECK(lseek(src, 0, SEEK_SET) == 0);
    CHECK(read(src, map + 1, 2) == 2 && map[1] == 'x' && map[2] == 'y');
    close(src);
    CHECK(fsync(fd) == 0);
    CHECK(munmap(map, 3 * PAGE) == 0);
    close(fd);
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    char bytes[3];
    CHECK(read(fd, bytes, 3) == 3 &&
          bytes[0] == 'B' && bytes[1] == 'x' && bytes[2] == 'y');
    close(fd);

    fd = open("/root/shared-unlink-test", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "u", 1) == 1);
    map = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    close(fd);
    CHECK(unlink("/root/shared-unlink-test") == 0);
    map[0] = 'v';
    CHECK(map[0] == 'v' && munmap(map, PAGE) == 0);

    const char *trunc_path = "/root/shared-trunc-test";
    fd = open(trunc_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "T", 1) == 1);
    map = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED && map[0] == 'T');
    close(fd);
    CHECK(truncate(trunc_path, 0) == 0);
    fd = open(trunc_path, O_RDWR);
    CHECK(fd >= 0 && write(fd, "U", 1) == 1 && map[0] == 'U');
    close(fd);
    fd = open(trunc_path, O_RDWR | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        volatile char beyond = map[0];
        (void)beyond;
        _exit(89);
    }
    CHECK(waitpid(child, &status, 0) == child &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    CHECK(munmap(map, PAGE) == 0);

    fd = open("/root/shared-empty-test", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    map = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(ftruncate(fd, 1) == 0);
    map[0] = 'E';
    CHECK(fsync(fd) == 0 && munmap(map, PAGE) == 0);
    close(fd);

    fd = open("/root/shared-race-test", O_RDWR | O_CREAT | O_TRUNC, 0644);
    char zeros[2] = {0, 0};
    CHECK(fd >= 0 && write(fd, zeros, 2) == 2);
    volatile char *racing = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, 0);
    CHECK(racing != MAP_FAILED);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        while (!racing[1]) racing[0]++;
        _exit(0);
    }
    for (int i = 0; i < 20; i++) CHECK(fsync(fd) == 0);
    racing[1] = 1;
    CHECK(waitpid(child, &status, 0) == child &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(fsync(fd) == 0);
    CHECK(munmap((void *)racing, PAGE) == 0);
    close(fd);
    puts("SHARED_OK");
    return 0;
}
