#include "network_control.h"
#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"

static int parse_ip(const char *text, uint32_t *result)
{
    uint32_t part[4] = {0};
    int index = 0, digits = 0;
    if (!text || !*text)
        return -1;
    for (const char *p = text; *p; p++) {
        if (*p == '.') {
            if (!digits || index == 3)
                return -1;
            index++;
            digits = 0;
        } else if (*p >= '0' && *p <= '9') {
            if (++digits > 3)
                return -1;
            part[index] = part[index] * 10 + *p - '0';
            if (part[index] > 255)
                return -1;
        } else
            return -1;
    }
    if (index != 3 || !digits)
        return -1;
    *result = part[0] << 24 | part[1] << 16 | part[2] << 8 | part[3];
    return 0;
}

static int parse_uint(const char *text, uint32_t *result)
{
    uint32_t value = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > (UINT32_MAX - (*text - '0')) / 10)
            return -1;
        value = value * 10 + *text - '0';
    }
    *result = value;
    return 0;
}

static int parse_cidr(char *text, uint32_t *ip, uint32_t *mask)
{
    char *slash = strchr(text, '/');
    if (!slash)
        return -1;
    *slash++ = 0;
    if (parse_ip(text, ip))
        return -1;
    if (strchr(slash, '.'))
        return parse_ip(slash, mask);
    uint32_t bits;
    if (parse_uint(slash, &bits) || bits > 32)
        return -1;
    *mask = bits ? 0xffffffffU << (32 - bits) : 0;
    return 0;
}

static int parse_if(const char *text, uint32_t *ifindex)
{
    uint32_t number;
    if (!text || strncmp(text, "eth", 3) || parse_uint(text + 3, &number) ||
        number >= NET_IF_COUNT_CAP)
        return -1;
    *ifindex = number + 1;
    net_if_info_t info;
    return net_if_get(*ifindex, &info);
}

static void print_ip(uint32_t address)
{
    printf("%u.%u.%u.%u", address >> 24, (address >> 16) & 255, (address >> 8) & 255,
           address & 255);
}

static unsigned prefix_bits(uint32_t mask)
{
    unsigned bits = 0;
    while (mask) {
        bits += mask & 1U;
        mask >>= 1;
    }
    return bits;
}

static int show(void)
{
    unsigned found = 0;
    for (uint32_t ifindex = 1; ifindex <= NET_IF_COUNT_CAP; ifindex++) {
        net_if_info_t info;
        int error = net_if_get(ifindex, &info);
        if (error == OS_ERR_NOT_FOUND)
            break;
        if (error)
            return error;
        found++;
        printf("eth%u %s MAC %x:%x:%x:%x:%x:%x\n", ifindex - 1, info.link_up ? "up" : "down",
               info.mac[0], info.mac[1], info.mac[2], info.mac[3], info.mac[4], info.mac[5]);
        for (unsigned i = 0; i < info.config.address_count; i++) {
            printf("  address ");
            print_ip(info.config.addresses[i].address);
            printf("/%u", prefix_bits(info.config.addresses[i].netmask));
            if (info.config.addresses[i].lease_seconds)
                printf(" lease %u", info.config.addresses[i].lease_seconds);
            printf("\n");
        }
        for (unsigned i = 0; i < info.config.route_count; i++) {
            net_if_route_t *route = &info.config.routes[i];
            printf("  route ");
            print_ip(route->network);
            printf("/%u via ", prefix_bits(route->netmask));
            print_ip(route->gateway);
            printf(" metric %u\n", route->metric);
        }
        if (info.config.dns) {
            printf("  dns ");
            print_ip(info.config.dns);
            printf("\n");
        }
    }
    if (!found)
        printf("netctl: no Ethernet interface\n");
    return found ? 0 : OS_ERR_UNAVAILABLE;
}

static int request(net_request_t *req)
{
    int result = net_request_submit(req);
    if (result)
        dprintf(2, "netctl: request failed (%d)\n", result);
    return result;
}

int main(char *argv[])
{
    int argc = 0;
    while (argv && argv[argc])
        argc++;
    if (!argc || (argc == 1 && !strcmp(argv[0], "show")))
        exit(show() ? 1 : 0);
    net_request_t req = {0};
    if (argc >= 4 && !strcmp(argv[0], "addr") &&
        (!strcmp(argv[1], "add") || !strcmp(argv[1], "del")) && argc == 4 &&
        !parse_if(argv[2], &req.ifindex)) {
        char text[64];
        if (strlen(argv[3]) >= sizeof(text))
            goto usage;
        strcpy(text, argv[3]);
        if (parse_cidr(text, &req.address.address, &req.address.netmask))
            goto usage;
        req.operation = !strcmp(argv[1], "add") ? NET_REQ_ADDR_ADD : NET_REQ_ADDR_DEL;
        exit(request(&req) ? 1 : 0);
    }
    if (argc == 8 && !strcmp(argv[0], "route") &&
        (!strcmp(argv[1], "add") || !strcmp(argv[1], "del")) && !strcmp(argv[3], "via") &&
        !strcmp(argv[5], "dev") && !strcmp(argv[7], "metric"))
        goto usage;
    if (argc == 9 && !strcmp(argv[0], "route") &&
        (!strcmp(argv[1], "add") || !strcmp(argv[1], "del")) && !strcmp(argv[3], "via") &&
        !strcmp(argv[5], "dev") && !strcmp(argv[7], "metric") && !parse_if(argv[6], &req.ifindex) &&
        !parse_ip(argv[4], &req.route.gateway) && !parse_uint(argv[8], &req.route.metric)) {
        char text[64];
        if (strlen(argv[2]) >= sizeof(text))
            goto usage;
        strcpy(text, argv[2]);
        if (parse_cidr(text, &req.route.network, &req.route.netmask))
            goto usage;
        req.operation = !strcmp(argv[1], "add") ? NET_REQ_ROUTE_ADD : NET_REQ_ROUTE_DEL;
        exit(request(&req) ? 1 : 0);
    }
    if (!strcmp(argv[0], "route") && argc >= 3 && argc <= 5 && !strcmp(argv[1], "get")) {
        uint32_t destination, source = 0;
        if (parse_ip(argv[2], &destination) ||
            (argc != 3 && (argc != 5 || strcmp(argv[3], "from") || parse_ip(argv[4], &source))))
            goto usage;
        net_route_result_t route;
        int result = net_route_query(destination, source, &route);
        if (result) {
            dprintf(2, "netctl: no route (%d)\n", result);
            exit(1);
        }
        print_ip(destination);
        printf(" via ");
        print_ip(route.next_hop);
        printf(" dev eth%u src ", route.ifindex - 1);
        print_ip(route.source);
        printf(" prefix ");
        print_ip(route.network);
        printf("/%u metric %u\n", prefix_bits(route.netmask), route.metric);
        exit(0);
    }
    if (argc == 3 && !strcmp(argv[0], "dhcp") && !parse_if(argv[1], &req.ifindex) &&
        (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        req.operation = !strcmp(argv[2], "on") ? NET_REQ_DHCP_ON : NET_REQ_DHCP_OFF;
        exit(request(&req) ? 1 : 0);
    }
    if (argc == 2 && !strcmp(argv[0], "mtu")) {
        uint32_t destination;
        if (parse_ip(argv[1], &destination))
            goto usage;
        int mtu = udp_path_mtu(destination);
        if (mtu < 0)
            exit(1);
        printf("%d\n", mtu);
        exit(0);
    }
    if ((!strcmp(argv[0], "clear") && argc == 1) ||
        (!strcmp(argv[0], "static") && argc >= 3 && argc <= 5)) {
        net_if_info_t info;
        if (net_if_get(1, &info) || net_if_get(2, &info) != OS_ERR_NOT_FOUND) {
            dprintf(2, "netctl: specify an interface on multi-NIC systems\n");
            exit(2);
        }
        req.ifindex = 1;
        if (!strcmp(argv[0], "clear"))
            req.operation = NET_REQ_CLEAR;
        else {
            req.operation = NET_REQ_STATIC_SET;
            if (parse_ip(argv[1], &req.lease.address) || parse_ip(argv[2], &req.lease.netmask) ||
                (argc >= 4 && parse_ip(argv[3], &req.lease.gateway)) ||
                (argc >= 5 && parse_ip(argv[4], &req.lease.dns)))
                goto usage;
        }
        exit(request(&req) ? 1 : 0);
    }
usage:
    dprintf(2, "usage: netctl [show|addr add/del ethN IP/PREFIX|route add/del PREFIX via GW dev "
               "ethN metric N|route get IP [from IP]|dhcp ethN on/off|mtu IP]\n");
    exit(2);
}
