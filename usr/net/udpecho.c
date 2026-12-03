#include "sysapi.h"
#include "uprintf.h"
#include "unet.h"
#include "mem.h"

static int parse_port(const char *text, uint16_t *port)
{
    unsigned value = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 6553)
            return -1;
        value = value * 10 + (unsigned)(*text - '0');
        if (value > 65535)
            return -1;
    }
    if (!value)
        return -1;
    *port = value;
    return 0;
}

static int direct_peer(const udp_peer_t *peer)
{
    for (uint32_t index = 1; index <= NET_IF_COUNT_CAP; index++) {
        net_if_info_t info;
        if (net_if_get(index, &info))
            break;
        if (!info.link_up)
            continue;
        for (unsigned i = 0; i < info.config.address_count; i++) {
            net_if_address_t *addr = &info.config.addresses[i];
            if (addr->netmask && (peer->ip & addr->netmask) == (addr->address & addr->netmask))
                return 1;
        }
    }
    return 0;
}

int main(char *argv[])
{
    uint16_t port;
    if (!argv || !argv[0] || argv[1] || parse_port(argv[0], &port)) {
        dprintf(2, "usage: udpecho port\n");
        return 2;
    }
    int socket = udp_open(port);
    if (socket < 0) {
        dprintf(2, "udpecho: cannot bind port %u\n", port);
        return 1;
    }
    char *bytes = malloc(UDP_RECV_MAX);
    if (!bytes) {
        dprintf(2, "udpecho: cannot allocate receive buffer\n");
        close(socket);
        return 1;
    }
    printf("udpecho: listening on port %u (direct subnet only)\n", port);
    for (;;) {
        udp_peer_t peer;
        int size = udp_recvfrom(socket, &peer, bytes, UDP_RECV_MAX, 10000);
        if (size == NET_ERR_TIMEOUT || size == NET_UDP_ERR_TRUNCATED)
            continue;
        if (size == NET_ERR_ICMP) {
            net_icmp_error_t error;
            if (net_get_error(socket, &error) == 1)
                dprintf(2, "udpecho: ICMP error type %u code %u for port %u\n", error.type,
                        error.code, error.peer.port);
            continue;
        }
        if (size < 0)
            break;
        if (direct_peer(&peer) && udp_sendto(socket, &peer, bytes, (size_t)size) != size)
            dprintf(2, "udpecho: reply failed\n");
    }
    free(bytes);
    close(socket);
    printf("udpecho: listener stopped\n");
    return 1;
}
