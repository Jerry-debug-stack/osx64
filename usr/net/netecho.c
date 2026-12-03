#include "sysapi.h"
#include "uprintf.h"
#include "unet.h"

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

int main(char *argv[])
{
    uint16_t port;
    if (!argv || !argv[0] || argv[1] || parse_port(argv[0], &port)) {
        dprintf(2, "usage: netecho port\n");
        return 2;
    }
    int listener = tcp_listen(port);
    if (listener < 0) {
        dprintf(2, "netecho: cannot listen on port %u\n", port);
        return 1;
    }
    printf("netecho: listening on port %u (direct subnet only)\n", port);
    for (;;) {
        udp_peer_t peer;
        int fd = tcp_accept(listener, &peer, 10000);
        if (fd == NET_ERR_TIMEOUT || fd == NET_TCP_ERR_ACCEPT_RETRY)
            continue;
        if (fd < 0)
            break;
        int direct = 0;
        for (uint32_t index = 1; index <= NET_IF_COUNT_CAP; index++) {
            net_if_info_t info;
            if (net_if_get(index, &info))
                break;
            if (!info.link_up)
                continue;
            for (unsigned i = 0; i < info.config.address_count; i++) {
                net_if_address_t *addr = &info.config.addresses[i];
                if (addr->netmask && (peer.ip & addr->netmask) == (addr->address & addr->netmask))
                    direct = 1;
            }
        }
        if (!direct) {
            close(fd);
            continue;
        }
        int failed = 0;
        uint64_t echoed = 0;
        for (;;) {
            char bytes[TCP_MSS_MAX];
            int size = tcp_recv(fd, bytes, sizeof(bytes), 8000);
            if (size == 0)
                break;
            if (size < 0 || tcp_send(fd, bytes, size, 8000) != size) {
                failed = 1;
                break;
            }
            echoed += (unsigned)size;
        }
        if (tcp_close(fd, 3000))
            failed = 1;
        if (failed)
            dprintf(2, "netecho: connection ended with an error\n");
        else
            printf("netecho: echoed %lu bytes\n", echoed);
    }
    close(listener);
    printf("netecho: listener stopped\n");
    return 1;
}
