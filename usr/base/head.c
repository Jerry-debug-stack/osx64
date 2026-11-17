#include "textutil.h"
#include "uprintf.h"
#include "ustring.h"

int main(char *argv[])
{
    size_t limit = 10;
    int arg = 0;
    if (argv && argv[0] && strcmp(argv[0], "-n") == 0) {
        if (!argv[1] || text_parse_count(argv[1], 1000000, &limit) != 0) {
            dprintf(2, "usage: head [-n N] [file] (N <= 1000000)\n");
            exit(2);
        }
        arg = 2;
    }
    if (argv && argv[arg] && argv[arg][0] == '-' && arg == 0) {
        dprintf(2, "usage: head [-n N] [file]\n");
        exit(2);
    }
    const char *path = argv ? argv[arg] : NULL;
    if (path && argv[arg + 1]) {
        dprintf(2, "usage: head [-n N] [file]\n");
        exit(2);
    }
    int fd = text_open_input(path);
    if (fd < 0) {
        dprintf(2, "head: cannot open %s\n", path);
        exit(1);
    }
    char block[4096];
    size_t lines = 0;
    int status = 0;
    while (lines < limit) {
        ssize_t amount = read(fd, block, sizeof(block));
        if (amount < 0) { status = 1; break; }
        if (!amount) break;
        size_t keep = (size_t)amount;
        for (size_t i = 0; i < (size_t)amount; i++) {
            if (block[i] == '\n' && ++lines == limit) {
                keep = i + 1;
                break;
            }
        }
        if (text_write(block, keep) != 0) { status = 1; break; }
    }
    if (fd != 0) close(fd);
    if (status) dprintf(2, "head: read or write failed\n");
    exit(status);
}
