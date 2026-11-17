#include "sysapi.h"
#include "udns.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || (argv[1] && argv[2])) {
        printf("usage: resolve hostname [DNS-server-IPv4]\n");
        exit(1);
    }
    uint32_t address, server;
    int result;
    if (argv[1]) {
        if (dns_parse_ipv4(argv[1], &server)) {
            printf("resolve: invalid DNS server address\n");
            exit(1);
        }
        result = dns_resolve_ipv4_at(argv[0], server, &address);
    } else {
        result = dns_resolve_ipv4(argv[0], &address);
    }
    if (result) {
        if (result == DNS_ERR_NO_SERVER)
            printf("resolve: no DNS server configured\n");
        else if (result == OS_ERR_UNAVAILABLE)
            printf("resolve: network unavailable\n");
        else if (result == DNS_ERR_NXDOMAIN)
            printf("resolve: name does not exist\n");
        else if (result == DNS_ERR_TRUNCATED)
            printf("resolve: DNS response remains truncated\n");
        else
            printf("resolve: lookup failed (%d)\n", result);
        exit(1);
    }
    printf("%s: %u.%u.%u.%u\n", argv[0], address >> 24,
           (address >> 16) & 255, (address >> 8) & 255, address & 255);
    exit(0);
}
