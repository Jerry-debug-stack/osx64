/* Standalone guest probe; installed only in a disposable QEMU image. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>

extern int getdents(int, void *, size_t);

static void require(int condition, const char *step)
{
    if (!condition) {
        printf("UNICODE_FAIL %s errno=%d\n", step, errno);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    const char *directory = "/root/unicode-probe-目录";
    const char *first = "/root/unicode-probe-目录/文件";
    const char *renamed = "/root/unicode-probe-目录/你好";
    const char *link = "/root/unicode-probe-目录/链接";
    require(argc == 2, "argument");
    require(strcmp(setlocale(LC_CTYPE, NULL), "C-UTF-8") == 0, "locale");
    wchar_t wc = 0;
    mbstate_t state = {0};
    require(mbrtowc(&wc, "中", 3, &state) == 3 && wc == 0x4e2d,
            "mbrtowc");
    require(wcwidth(wc) == 2, "wcwidth");
    char encoded[8] = {0};
    memset(&state, 0, sizeof(state));
    require(wcrtomb(encoded, wc, &state) == 3 &&
            memcmp(encoded, "中", 3) == 0, "wcrtomb");
    require(pathconf("/root", _PC_NAME_MAX) == 255 &&
            pathconf("/root", _PC_PATH_MAX) == 4096, "pathconf-limits");

    if (strcmp(argv[1], "bad-disk") == 0) {
        int fd = open("/run/os/bin", O_RDONLY | O_DIRECTORY);
        require(fd >= 0, "bad-disk-open");
        char entries[4096];
        int n;
        do {
            errno = 0;
            n = getdents(fd, entries, sizeof(entries));
        } while (n > 0);
        require(n < 0 && errno == EILSEQ, "bad-disk-getdents");
        close(fd);
        puts("INVALID_DIRENT_PASS");
        return 0;
    }

    if (strcmp(argv[1], "create") == 0) {
        require(mkdir(directory, 0755) == 0, "mkdir");
        int fd = open(first, O_CREAT | O_WRONLY, 0644);
        require(fd >= 0, "create");
        require(write(fd, "unicode\n", 8) == 8 && close(fd) == 0,
                "write");
        require(rename(first, renamed) == 0, "rename");
        require(symlink(renamed, link) == 0, "symlink");
        char maximum[262] = "/root/";
        memset(maximum + 6, 'm', 255);
        maximum[261] = 0;
        fd = open(maximum, O_CREAT | O_WRONLY, 0644);
        require(fd >= 0 && close(fd) == 0, "name-255-create");
        fd = open("/root", O_RDONLY | O_DIRECTORY);
        require(fd >= 0, "name-255-dir");
        char records[4096];
        int found_maximum = 0, nrecords;
        while ((nrecords = getdents(fd, records, sizeof(records))) > 0) {
            for (int offset = 0; offset < nrecords;) {
                struct dirent *entry = (struct dirent *)(records + offset);
                require(entry->d_reclen >= sizeof(struct dirent) + 1 &&
                        offset + entry->d_reclen <= nrecords,
                        "name-255-record");
                if (strcmp(entry->d_name, maximum + 6) == 0)
                    found_maximum = 1;
                offset += entry->d_reclen;
            }
        }
        require(nrecords == 0 && found_maximum && close(fd) == 0 &&
                unlink(maximum) == 0, "name-255-getdents");
        char too_long[270] = "/root/";
        memset(too_long + 6, 'a', 256);
        too_long[262] = 0;
        errno = 0;
        require(open(too_long, O_CREAT | O_WRONLY, 0644) < 0 &&
                errno == ENAMETOOLONG, "name-limit");
        char long_path[4097];
        long_path[0] = '/';
        memset(long_path + 1, 'd', sizeof(long_path) - 2);
        long_path[sizeof(long_path) - 1] = 0;
        errno = 0;
        require(open(long_path, O_RDONLY) < 0 &&
                errno == ENAMETOOLONG, "path-limit");
        errno = 0;
        require(open("/root/\xff", O_CREAT | O_WRONLY, 0644) < 0 &&
                errno == EILSEQ, "invalid-name");
        const char *invalid[] = {
            "/root/\xc0\xaf",       /* overlong */
            "/root/\xed\xa0\x80", /* surrogate */
            "/root/\xf4\x90\x80\x80", /* above U+10FFFF */
            "/root/\xe4\xb8",      /* truncated */
        };
        for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
            errno = 0;
            require(open(invalid[i], O_CREAT | O_WRONLY, 0644) < 0 &&
                    errno == EILSEQ, "invalid-sequence");
        }
        const char *supplementary = "/root/\xf0\x9f\x98\x80";
        fd = open(supplementary, O_CREAT | O_WRONLY, 0644);
        require(fd >= 0 && close(fd) == 0 && unlink(supplementary) == 0,
                "supplementary-name");
        errno = 0;
        require(symlink("/root/\xff", "/root/invalid-link") < 0 &&
                errno == EILSEQ, "invalid-link-target");
        sync();
        puts("UNICODE_CREATE_PASS");
    } else {
        require(strcmp(argv[1], "verify") == 0, "argument");
        int fd = open(link, O_RDONLY);
        require(fd >= 0, "open-link");
        char data[16] = {0};
        require(read(fd, data, sizeof(data)) == 8 &&
                strcmp(data, "unicode\n") == 0, "read-link");
        close(fd);
        char target[128] = {0};
        require(readlink(link, target, sizeof(target)) ==
                (ssize_t)strlen(renamed) &&
                strcmp(target, renamed) == 0, "readlink");
        DIR *dir = opendir(directory);
        require(dir != NULL, "opendir");
        int found = 0;
        struct dirent *entry;
        while ((entry = readdir(dir)))
            if (strcmp(entry->d_name, "你好") == 0) found = 1;
        require(found && closedir(dir) == 0, "readdir");
        puts("UNICODE_VERIFY_PASS");
    }
    return 0;
}
