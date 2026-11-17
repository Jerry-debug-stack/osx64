#include "sysapi.h"
#include "udns.h"
#include "uprintf.h"

int main(char *argv[])
{
    uint32_t destination;
    if (!argv || !argv[0] || argv[1]) {
        dprintf(2, "usage: ping IPv4-address|hostname\n");
        exit(2);
    }
    if (dns_parse_ipv4(argv[0], &destination) &&
        dns_resolve_ipv4(argv[0], &destination)) {
        dprintf(2, "ping: cannot resolve %s\n", argv[0]);
        exit(1);
    }
    int failed = 0;
    for (int n = 0; n < 4; n++) {
        int result = net_ping(destination, 2000);
        if (result >= 0)
            printf("reply from %s: time=%d ms\n", argv[0], result);
        else if (result == NET_PING_ERR_NO_REPLY) {
            dprintf(2, "ping: no reply from %s (error %d)\n", argv[0], result);
            failed++;
        } else {
            dprintf(2, "ping: request to %s failed (%d)\n",
                    argv[0], result);
            failed++;
        }
    }
    exit(failed ? 1 : 0);
}
