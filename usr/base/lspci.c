#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "sysinfo.h"

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("usage: lspci\n");
        exit(1);
    }
    int fd = open("/sys/pci", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        printf("lspci: /sys/pci unavailable\n");
        exit(1);
    }
    printf("ADDR VENDOR DEVICE CLASS\n");
    int status = 0;
    char name[64], dir[96], vendor[32], device[32], class_code[32];
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (next == 0) break;
        if (next < 0) { status = 1; break; }
        u_format(dir, sizeof(dir), "/sys/pci/%s", name);
        if (sysinfo_read_attr(dir, "vendor", vendor, sizeof(vendor)) ||
            sysinfo_read_attr(dir, "device", device, sizeof(device)) ||
            sysinfo_read_attr(dir, "class", class_code,
                              sizeof(class_code))) {
            printf("%s unavailable\n", name);
            status = 1;
            continue;
        }
        printf("%s %s %s %s\n", name, vendor, device, class_code);
    }
    close(fd);
    exit(status);
}
