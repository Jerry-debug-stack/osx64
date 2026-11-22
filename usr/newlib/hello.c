#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *path = "/root/newlib-test.txt";
static const char message[] = "newlib file write\n";

int main(int argc, char **argv, char **envp)
{
    printf("newlib hello: argc=%d\n", argc);
    for (int i = 0; i < argc; i++)
        printf("argv[%d]=%s\n", i, argv[i]);
    printf("env0=%s\n", envp && envp[0] ? envp[0] : "(null)");

    void *memory = malloc(12345);
    if (!memory) {
        perror("malloc");
        return 1;
    }
    if ((uintptr_t)memory % 16 != 0) {
        printf("malloc alignment failed: %p\n", memory);
        return 1;
    }
    memset(memory, 0x5a, 12345);
    memory = realloc(memory, 32768);
    if (!memory) {
        perror("realloc");
        return 1;
    }
    memset(memory, 0xa5, 32768);
    free(memory);
    printf("malloc/realloc/free ok\n");

    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        perror("open(write)");
        return 1;
    }
    ssize_t written = write(fd, message, sizeof(message) - 1);
    if (written != (ssize_t)(sizeof(message) - 1)) {
        perror("write");
        close(fd);
        return 1;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) {
        perror("lseek");
        close(fd);
        return 1;
    }
    if (close(fd) != 0) {
        perror("close(write)");
        return 1;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open(read)");
        return 1;
    }
    char buffer[64] = {0};
    ssize_t read_count = read(fd, buffer, sizeof(buffer) - 1);
    if (read_count != (ssize_t)(sizeof(message) - 1)) {
        perror("read");
        close(fd);
        return 1;
    }
    close(fd);

    printf("read back (%ld): %s", (long)read_count, buffer);
    if (memcmp(buffer, message, sizeof(message) - 1) != 0) {
        printf("file content mismatch\n");
        return 1;
    }
    printf("file io ok\n");
    printf("isatty(1)=%d\n", isatty(1));
    int tty_fd = open(path, O_RDONLY);
    printf("isatty(file)=%d\n", isatty(tty_fd));
    close(tty_fd);

    const char *append_path = "/root/newlib-append.txt";
    int append_fd = open(append_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (append_fd < 0 || write(append_fd, "one\n", 4) != 4 || close(append_fd) != 0) {
        perror("append first write");
        return 1;
    }
    append_fd = open(append_path, O_WRONLY | O_APPEND);
    if (append_fd < 0 || write(append_fd, "two\n", 4) != 4 || close(append_fd) != 0) {
        perror("append second write");
        return 1;
    }
    append_fd = open(append_path, O_RDONLY);
    char append_buffer[16] = {0};
    ssize_t append_count = read(append_fd, append_buffer, sizeof(append_buffer) - 1);
    close(append_fd);
    if (append_count != 8 || memcmp(append_buffer, "one\ntwo\n", 8) != 0) {
        printf("append flags failed: %s\n", append_buffer);
        return 1;
    }
    printf("append=one_twoline\n");

    FILE *stream = fopen("/root/newlib-stdio.txt", "w");
    if (!stream) {
        perror("fopen(w)");
        return 1;
    }
    if (fputs("newlib stdio\n", stream) == EOF || fclose(stream) != 0) {
        perror("stdio write");
        return 1;
    }
    stream = fopen("/root/newlib-stdio.txt", "r");
    if (!stream) {
        perror("fopen(r)");
        return 1;
    }
    char line[64] = {0};
    if (!fgets(line, sizeof(line), stream)) {
        perror("fgets");
        fclose(stream);
        return 1;
    }
    if (fclose(stream) != 0) {
        perror("fclose");
        return 1;
    }
    printf("stdio read: %s", line);

    struct stat file_status;
    if (stat(path, &file_status) != 0) {
        perror("stat");
        return 1;
    }
    printf("stat size=%ld\n", (long)file_status.st_size);

    time_t now = time(NULL);
    printf("time=%ld\n", (long)now);

    int missing = open("/root/newlib-definitely-missing", O_RDONLY);
    printf("missing open=%d errno=%d\n", missing, errno);
    if (missing >= 0 || errno != ENOENT) {
        printf("errno mapping failed\n");
        return 1;
    }

    FILE *missing_stream = fopen("/root/newlib-definitely-missing", "r");
    printf("fopen missing null=%d errno=%d\n", missing_stream == NULL, errno);
    if (missing_stream || errno != ENOENT) {
        printf("stdio errno mapping failed\n");
        return 1;
    }

    printf("getpid=%d\n", (int)getpid());
    return 0;
}
