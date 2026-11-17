#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "sysinfo.h"

static int list_controllers(void)
{
    int fd = open("/sys/usb/controllers", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return -1;
    char name[64], dir[96], interface[32];
    int status = 0;
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (!next) break;
        if (next < 0) { status = -1; break; }
        u_format(dir, sizeof(dir), "/sys/usb/controllers/%s", name);
        if (sysinfo_read_attr(dir, "interface", interface,
                              sizeof(interface))) strcpy(interface, "unknown");
        printf("controller %s %s\n", name, interface);
    }
    close(fd);
    return status;
}

static int list_disks(void)
{
    int fd = open("/sys/usb/disks", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return -1;
    char name[64], dir[96], vendor[32], product[32], speed[32];
    char controller[16], port[16];
    int status = 0;
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (!next) break;
        if (next < 0) { status = -1; break; }
        u_format(dir, sizeof(dir), "/sys/usb/disks/%s", name);
        if (sysinfo_read_attr(dir, "vendor_id", vendor, sizeof(vendor)) ||
            sysinfo_read_attr(dir, "product_id", product,
                              sizeof(product)) ||
            sysinfo_read_attr(dir, "speed_kbps", speed,
                              sizeof(speed))) {
            dprintf(2, "lsusb: disk %s unavailable\n", name);
            status = -1;
            continue;
        }
        if (sysinfo_read_attr(dir, "controller", controller,
                              sizeof(controller))) strcpy(controller, "-");
        if (sysinfo_read_attr(dir, "root_port", port,
                              sizeof(port))) strcpy(port, "-");
        printf("disk %s %s:%s %s kbps at %s port %s\n", name, vendor,
               product, speed, controller, port);
    }
    close(fd);
    return status;
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        dprintf(2, "usage: lsusb\n");
        exit(2);
    }
    if (list_controllers() || list_disks()) {
        dprintf(2, "lsusb: /sys/usb unavailable or incomplete\n");
        exit(1);
    }
    exit(0);
}
