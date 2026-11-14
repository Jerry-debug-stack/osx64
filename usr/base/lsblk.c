#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "sysinfo.h"

static int decimal(const char *text, uint64_t *value)
{
    uint64_t result = 0;
    if (!*text) return -1;
    while (*text) {
        if (*text < '0' || *text > '9') return -1;
        unsigned digit = *text++ - '0';
        if (result > (UINT64_MAX - digit) / 10) return -1;
        result = result * 10 + digit;
    }
    *value = result;
    return 0;
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("usage: lsblk\n");
        exit(1);
    }
    int fd = open("/sys/block", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        printf("lsblk: /sys/block unavailable\n");
        exit(1);
    }
    printf("NAME LOGICAL_BYTES BLOCKS SIZE_BYTES STATE\n");
    int status = 0;
    char name[64], dir[96], block_size[32], blocks[32], state[32];
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (next == 0) break;
        if (next < 0) { status = 1; break; }
        u_format(dir, sizeof(dir), "/sys/block/%s", name);
        if (sysinfo_read_attr(dir, "logical_block_bytes", block_size,
                              sizeof(block_size)) ||
            sysinfo_read_attr(dir, "blocks", blocks, sizeof(blocks)) ||
            sysinfo_read_attr(dir, "state", state, sizeof(state))) {
            printf("%s unavailable\n", name);
            status = 1;
            continue;
        }
        uint64_t unit, count;
        if (decimal(block_size, &unit) || decimal(blocks, &count) ||
            (unit && count > UINT64_MAX / unit)) {
            printf("%s %s %s - %s\n", name, block_size, blocks, state);
            status = 1;
            continue;
        }
        printf("%s %s %s %lu %s\n", name, block_size, blocks,
               unit * count, state);
    }
    close(fd);
    exit(status);
}
