/* Standalone newlib test program; installed only in a disposable QEMU disk. */
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TEST_FILE "/mnt/TIME.TXT"

static int check_time(int64_t atime, int64_t mtime)
{
    struct stat st;
    if (stat(TEST_FILE, &st) < 0) {
        perror("stat");
        return 1;
    }
    if (st.st_atim.tv_sec != atime || st.st_mtim.tv_sec != mtime) {
        printf("TIME_MISMATCH atime=%lld mtime=%lld\n",
               (long long)st.st_atim.tv_sec, (long long)st.st_mtim.tv_sec);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "write")) {
        int fd = open(TEST_FILE, O_CREAT | O_RDWR, 0644);
        if (fd < 0) { perror("open"); return 1; }
        struct timespec times[2] = {{-123456789, 0}, {2208988800LL, 0}};
        if (utimensat(AT_FDCWD, TEST_FILE, times, 0) < 0 ||
            check_time(-123456789, 2208988800LL)) {
            perror("utimensat");
            close(fd);
            return 1;
        }
        times[1].tv_sec = 4300000000LL;
        if (utimensat(AT_FDCWD, TEST_FILE, times, 0) < 0 ||
            check_time(-123456789, 4300000000LL) || fsync(fd) < 0) {
            perror("time/fsync");
            close(fd);
            return 1;
        }
        close(fd);
        puts("EXT_TIME_WRITE_OK");
        return 0;
    }
    if (!strcmp(argv[1], "verify")) {
        if (check_time(-123456789, 4300000000LL)) return 1;
        puts("EXT_TIME_READBACK_OK");
        return 0;
    }
    if (!strcmp(argv[1], "legacy")) {
        int fd = open(TEST_FILE, O_CREAT | O_RDWR, 0644);
        if (fd < 0) { perror("open"); return 1; }
        struct timespec times[2] = {{-123456789, 0}, {2147483647, 0}};
        if (utimensat(AT_FDCWD, TEST_FILE, times, 0) < 0 ||
            check_time(-123456789, 2147483647)) {
            perror("legacy time");
            close(fd);
            return 1;
        }
        times[1].tv_sec = 2208988800LL;
        errno = 0;
        if (utimensat(AT_FDCWD, TEST_FILE, times, 0) == 0 ||
            errno != EINVAL || check_time(-123456789, 2147483647)) {
            puts("LEGACY_OVERFLOW_ACCEPTED");
            close(fd);
            return 1;
        }
        close(fd);
        puts("EXT_LEGACY_RANGE_OK");
        return 0;
    }
    return 2;
}
