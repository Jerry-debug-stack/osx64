/* Standalone QEMU probe; build manually with the newlib link set. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { BLOCK_SIZE = 1024, PER_BLOCK = BLOCK_SIZE / 4 };
static const off_t boundary =
    (12 + PER_BLOCK + PER_BLOCK * PER_BLOCK) * BLOCK_SIZE;

static int at_byte(int fd, off_t offset, char *value, int write_out)
{
    if (lseek(fd, offset, SEEK_SET) != offset) return -1;
    return write_out ? (write(fd, value, 1) == 1 ? 0 : -1) :
                       (read(fd, value, 1) == 1 ? 0 : -1);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fputs("usage: ext2-triple-probe write|verify|verify-range|shrink|verify-shrink|cut-double|verify-double|zero FILE\n", stderr);
        return 2;
    }
    int fd = open(argv[2], O_RDWR | O_CREAT, 0644);
    if (fd < 0) { perror("open"); return 1; }
    int rc = 0;
    char value = 0;
    if (!strcmp(argv[1], "write")) {
        value = 'D';
        if (at_byte(fd, boundary - BLOCK_SIZE, &value, 1)) rc = 1;
        value = 'T';
        if (!rc && at_byte(fd, boundary + 20, &value, 1)) rc = 1;
        value = 'X';
        if (!rc && at_byte(fd, boundary + 2 * BLOCK_SIZE, &value, 1)) rc = 1;
    } else if (!strcmp(argv[1], "verify")) {
        if (at_byte(fd, boundary - BLOCK_SIZE, &value, 0) || value != 'D') rc = 1;
        if (!rc && (at_byte(fd, boundary + 20, &value, 0) || value != 'T')) rc = 1;
        if (!rc && (at_byte(fd, boundary + BLOCK_SIZE, &value, 0) || value != 0)) rc = 1;
        if (!rc && (at_byte(fd, boundary + 2 * BLOCK_SIZE, &value, 0) || value != 'X')) rc = 1;
    } else if (!strcmp(argv[1], "verify-range")) {
        /* The last marker is at the final byte of this read; EOF follows. */
        char data[3 * BLOCK_SIZE + 1];
        if (lseek(fd, boundary - BLOCK_SIZE, SEEK_SET) !=
            boundary - BLOCK_SIZE || read(fd, data, sizeof(data)) !=
            (ssize_t)sizeof(data)) rc = 1;
        if (!rc) {
            for (size_t i = 0; i < sizeof(data); i++) {
                char expected = i == 0 ? 'D' :
                                i == BLOCK_SIZE + 20 ? 'T' :
                                i == 3 * BLOCK_SIZE ? 'X' : 0;
                if (data[i] != expected) { rc = 1; break; }
            }
        }
    } else if (!strcmp(argv[1], "shrink")) {
        if (ftruncate(fd, boundary + BLOCK_SIZE)) rc = 1;
    } else if (!strcmp(argv[1], "verify-shrink")) {
        struct stat st;
        if (fstat(fd, &st) || st.st_size != boundary + BLOCK_SIZE ||
            at_byte(fd, boundary + 20, &value, 0) || value != 'T') rc = 1;
        if (!rc && (lseek(fd, boundary + BLOCK_SIZE, SEEK_SET) !=
                    boundary + BLOCK_SIZE || read(fd, &value, 1) != 0)) rc = 1;
    } else if (!strcmp(argv[1], "cut-double")) {
        if (ftruncate(fd, boundary)) rc = 1;
    } else if (!strcmp(argv[1], "verify-double")) {
        struct stat st;
        if (fstat(fd, &st) || st.st_size != boundary ||
            at_byte(fd, boundary - BLOCK_SIZE, &value, 0) || value != 'D') rc = 1;
        if (!rc && (lseek(fd, boundary, SEEK_SET) != boundary ||
                    read(fd, &value, 1) != 0)) rc = 1;
    } else if (!strcmp(argv[1], "zero")) {
        if (ftruncate(fd, 0)) rc = 1;
    } else rc = 2;
    if (fsync(fd)) rc = 1;
    close(fd);
    printf("ext2 triple %s: %s\n", argv[1], rc ? "FAIL" : "OK");
    return rc;
}
