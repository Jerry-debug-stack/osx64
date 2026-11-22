#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"

static int parse_ip(const char *text, uint32_t *result)
{
    uint32_t part[4] = {0};
    int index = 0, digits = 0;
    if (!text || !*text) return -1;
    for (const char *p = text; *p; p++) {
        if (*p == '.') {
            if (!digits || index == 3) return -1;
            index++;
            digits = 0;
        } else if (*p >= '0' && *p <= '9') {
            if (++digits > 3) return -1;
            part[index] = part[index] * 10 + *p - '0';
            if (part[index] > 255) return -1;
        } else {
            return -1;
        }
    }
    if (index != 3 || !digits) return -1;
    *result = (part[0] << 24) | (part[1] << 16) |
              (part[2] << 8) | part[3];
    return 0;
}

static void print_ip(uint32_t address)
{
    printf("%u.%u.%u.%u", address >> 24, (address >> 16) & 255,
           (address >> 8) & 255, address & 255);
}

static void manual_override(void)
{
    /* Keep an active netmanager from taking back an explicit netctl change. */
    (void)mkdir("/run/network", 0755);
    int fd = open("/run/network/manual", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
}

static int show(void)
{
    net_interface_info_t info;
    if (net_get_info(&info)) {
        printf("netctl: no supported Ethernet device\n");
        return -1;
    }
    printf("Ethernet %s MAC %x:%x:%x:%x:%x:%x\n",
           info.link_up ? "up" : "down",
           info.mac[0], info.mac[1], info.mac[2],
           info.mac[3], info.mac[4], info.mac[5]);
    printf("address "); print_ip(info.ipv4.address);
    printf(" mask "); print_ip(info.ipv4.netmask);
    printf(" gateway "); print_ip(info.ipv4.gateway);
    printf(" dns "); print_ip(info.ipv4.dns);
    if (info.ipv4.lease_seconds)
        printf(" lease %u seconds remaining %u seconds",
               info.ipv4.lease_seconds, info.lease_remaining_seconds);
    printf("\n");
    return 0;
}

int main(char *argv[])
{
    int argc = 0;
    while (argv && argv[argc]) argc++;
    if (argc == 0 || (argc == 1 && !strcmp(argv[0], "show")))
        exit(show() ? 1 : 0);
    net_ipv4_config_t config = {0};
    if (argc == 1 && !strcmp(argv[0], "clear")) {
        if (net_set_config(&config)) {
            printf("netctl: could not clear network configuration\n");
            exit(1);
        }
        manual_override();
        exit(show() ? 1 : 0);
    }
    uint32_t destination;
    if (argc == 2 && !strcmp(argv[0], "mtu") &&
        !parse_ip(argv[1], &destination)) {
        int mtu = udp_path_mtu(destination);
        if (mtu < 0) {
            printf("netctl: no route to destination\n");
            exit(1);
        }
        printf("UDP path MTU estimate to ");
        print_ip(destination);
        printf(": %d bytes; UDP payload without IP fragments: %d bytes\n",
               mtu, mtu - 28);
        exit(0);
    }
    if (argc >= 3 && argc <= 5 && !strcmp(argv[0], "static") &&
        !parse_ip(argv[1], &config.address) &&
        !parse_ip(argv[2], &config.netmask) &&
        (argc < 4 || !parse_ip(argv[3], &config.gateway)) &&
        (argc < 5 || !parse_ip(argv[4], &config.dns))) {
        int conflict = net_probe_address(config.address, config.netmask);
        if (conflict != NET_PROBE_AVAILABLE) {
            dprintf(2, conflict == NET_PROBE_CONFLICT ?
                   "netctl: address already in use\n" :
                                  "netctl: could not verify address\n");
            exit(1);
        }
        if (net_set_config(&config)) {
            dprintf(2, "netctl: invalid address, mask, or gateway\n");
            exit(1);
        }
        manual_override();
        exit(show() ? 1 : 0);
    }
    dprintf(2, "usage: netctl [show|clear|mtu IP|static IP MASK [GATEWAY [DNS]]]\n");
    exit(2);
}
