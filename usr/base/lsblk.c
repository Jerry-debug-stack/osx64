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
    int identity = argv && argv[0] && strcmp(argv[0], "-i") == 0;
    if (argv && argv[0] && (!identity || argv[1])) {
        dprintf(2, "usage: lsblk [-i]\n");
        exit(2);
    }
    int fd = open("/sys/block", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        dprintf(2, "lsblk: /sys/block unavailable\n");
        exit(1);
    }
    if (identity)
        printf("NAME BUS CONTROLLER PORT LINK_KBPS MODEL / SERIAL / FIRMWARE / USB_ID\n");
    else
        printf("NAME LOGICAL_BYTES BLOCKS SIZE_BYTES STATE\n");
    int status = 0;
    char name[64], dir[96], block_size[32], blocks[32], state[32];
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (next == 0) break;
        if (next < 0) { status = 1; break; }
        u_format(dir, sizeof(dir), "/sys/block/%s", name);
        if (identity) {
            char bus[16], controller[16], port[16], link[32];
            char model[64], serial[32], firmware[16];
            char vendor[16], product[16];
            if (sysinfo_read_attr(dir, "bus", bus, sizeof(bus)))
                strcpy(bus, "-");
            if (sysinfo_read_attr(dir, "controller", controller,
                                  sizeof(controller))) strcpy(controller, "-");
            if (sysinfo_read_attr(dir, "port", port, sizeof(port)))
                strcpy(port, "-");
            if (sysinfo_read_attr(dir, "link_kbps", link, sizeof(link)))
                strcpy(link, "-");
            if (sysinfo_read_attr(dir, "model", model, sizeof(model)))
                strcpy(model, "-");
            if (sysinfo_read_attr(dir, "serial", serial, sizeof(serial)))
                strcpy(serial, "-");
            if (sysinfo_read_attr(dir, "firmware", firmware,
                                  sizeof(firmware))) strcpy(firmware, "-");
            if (sysinfo_read_attr(dir, "vendor_id", vendor,
                                  sizeof(vendor))) strcpy(vendor, "-");
            if (sysinfo_read_attr(dir, "product_id", product,
                                  sizeof(product))) strcpy(product, "-");
            printf("%s %s %s %s %s %s / %s / %s / %s:%s\n", name, bus,
                   controller, port, link, model, serial, firmware,
                   vendor, product);
            continue;
        }
        if (sysinfo_read_attr(dir, "logical_block_bytes", block_size,
                              sizeof(block_size)) ||
            sysinfo_read_attr(dir, "blocks", blocks, sizeof(blocks)) ||
            sysinfo_read_attr(dir, "state", state, sizeof(state))) {
            dprintf(2, "lsblk: %s unavailable\n", name);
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
