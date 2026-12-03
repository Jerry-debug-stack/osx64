#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "sysinfo.h"

static unsigned hex_value(const char *text)
{
    unsigned value = 0;
    if (text[0] == '0' && text[1] == 'x')
        text += 2;
    for (; *text; text++) {
        unsigned digit;
        if (*text >= '0' && *text <= '9')
            digit = *text - '0';
        else if (*text >= 'a' && *text <= 'f')
            digit = *text - 'a' + 10;
        else if (*text >= 'A' && *text <= 'F')
            digit = *text - 'A' + 10;
        else
            return 0;
        value = value * 16 + digit;
    }
    return value;
}

static const char *vendor_name(unsigned id)
{
    switch (id) {
        case 0x1002:
            return "AMD/ATI";
        case 0x1022:
            return "AMD";
        case 0x10de:
            return "NVIDIA";
        case 0x10ec:
            return "Realtek";
        case 0x1234:
            return "Bochs/QEMU";
        case 0x1af4:
            return "Red Hat/QEMU";
        case 0x1b21:
            return "ASMedia";
        case 0x1b36:
            return "QEMU";
        case 0x1912:
            return "Renesas";
        case 0x197b:
            return "JMicron";
        case 0x8086:
            return "Intel";
        default:
            return "Unknown vendor";
    }
}

static const char *class_name(unsigned code)
{
    unsigned base = (code >> 16) & 255, sub = (code >> 8) & 255;
    unsigned interface = code & 255;
    if (base == 1 && sub == 6)
        return "SATA controller";
    if (base == 1 && sub == 8)
        return "NVMe controller";
    if (base == 1)
        return "Storage controller";
    if (base == 2 && sub == 0)
        return "Ethernet controller";
    if (base == 2)
        return "Network controller";
    if (base == 3)
        return "Display controller";
    if (base == 4)
        return "Multimedia controller";
    if (base == 7)
        return "Communication controller";
    if (base == 8 && sub == 5)
        return "SD host controller";
    if (base == 8)
        return "System peripheral";
    if (base == 6 && sub == 0)
        return "Host bridge";
    if (base == 6 && sub == 1)
        return "ISA bridge";
    if (base == 6 && sub == 4)
        return "PCI bridge";
    if (base == 6)
        return "Bridge";
    if (base == 0x0c && sub == 3) {
        switch (interface) {
            case 0x00:
                return "USB UHCI controller";
            case 0x10:
                return "USB OHCI controller";
            case 0x20:
                return "USB EHCI controller";
            case 0x30:
                return "USB xHCI controller";
            default:
                return "USB controller";
        }
    }
    if (base == 0x0c && sub == 0)
        return "IEEE 1394 controller";
    if (base == 0x0c)
        return "Serial bus controller";
    return "PCI device";
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        dprintf(2, "usage: lspci\n");
        exit(2);
    }
    int fd = open("/sys/pci", O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        dprintf(2, "lspci: /sys/pci unavailable\n");
        exit(1);
    }
    int status = 0;
    char name[64], dir[96], vendor[32], device[32], class_code[32];
    for (;;) {
        int next = sysinfo_next_dir(fd, name, sizeof(name));
        if (next == 0)
            break;
        if (next < 0) {
            status = 1;
            break;
        }
        u_format(dir, sizeof(dir), "/sys/pci/%s", name);
        if (sysinfo_read_attr(dir, "vendor", vendor, sizeof(vendor)) ||
            sysinfo_read_attr(dir, "device", device, sizeof(device)) ||
            sysinfo_read_attr(dir, "class", class_code, sizeof(class_code))) {
            dprintf(2, "lspci: %s unavailable\n", name);
            status = 1;
            continue;
        }
        printf("%s %s: %s [%s:%s] class %s\n", name, class_name(hex_value(class_code)),
               vendor_name(hex_value(vendor)), vendor, device, class_code);
    }
    close(fd);
    exit(status);
}
