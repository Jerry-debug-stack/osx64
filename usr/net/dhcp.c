#include "sysapi.h"
#include "uprintf.h"
#include "ustring.h"

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_DECLINE 4
#define DHCP_ACK 5
#define DHCP_NAK 6
#define DHCP_PACKET_BYTES 300

typedef struct dhcp_reply {
    uint32_t address;
    uint32_t server;
    uint32_t mask;
    uint32_t router;
    uint32_t dns;
    uint32_t lease;
    uint32_t t1;
    uint32_t t2;
    uint8_t type;
    uint8_t has_mask;
    uint8_t has_lease;
    uint8_t has_server;
} dhcp_reply_t;

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static int uptime_ms(uint64_t *value)
{
    utimespec_t now;
    if (clock_gettime(&now)) return -1;
    *value = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return 0;
}

static void option(uint8_t *packet, unsigned *at, uint8_t code,
                   const uint8_t *value, uint8_t length)
{
    packet[(*at)++] = code;
    packet[(*at)++] = length;
    memcpy(packet + *at, value, length);
    *at += length;
}

static void make_request(uint8_t packet[DHCP_PACKET_BYTES],
                         uint8_t type, uint32_t xid, const uint8_t mac[6],
                         uint32_t address, uint32_t server)
{
    static const uint8_t parameters[] = {1, 3, 6, 51, 58, 59};
    memset(packet, 0, DHCP_PACKET_BYTES);
    packet[0] = 1; /* BOOTREQUEST over Ethernet. */
    packet[1] = 1;
    packet[2] = 6;
    put32(packet + 4, xid);
    packet[10] = 0x80; /* Broadcast before we have the offered address. */
    memcpy(packet + 28, mac, 6);
    packet[236] = 99;
    packet[237] = 130;
    packet[238] = 83;
    packet[239] = 99;
    unsigned at = 240;
    option(packet, &at, 53, &type, 1);
    uint8_t client_id[7] = {1};
    memcpy(client_id + 1, mac, 6);
    option(packet, &at, 61, client_id, sizeof(client_id));
    option(packet, &at, 55, parameters, sizeof(parameters));
    if (type == DHCP_REQUEST || type == DHCP_DECLINE) {
        uint8_t ip[4], id[4];
        put32(ip, address);
        put32(id, server);
        option(packet, &at, 50, ip, sizeof(ip));
        option(packet, &at, 54, id, sizeof(id));
    }
    packet[at] = 255;
}

static int parse_reply(const uint8_t *packet, int size,
                       uint32_t xid, const uint8_t mac[6],
                       dhcp_reply_t *reply)
{
    if (size < 241 || packet[0] != 2 || packet[1] != 1 ||
        packet[2] != 6 || get32(packet + 4) != xid ||
        memcmp(packet + 28, mac, 6) ||
        get32(packet + 236) != 0x63825363U)
        return -1;
    memset(reply, 0, sizeof(*reply));
    reply->address = get32(packet + 16);
    bool ended = false;
    for (int at = 240; at < size;) {
        uint8_t code = packet[at++];
        if (code == 0) continue;
        if (code == 255) { ended = true; break; }
        if (at == size) return -1;
        uint8_t len = packet[at++];
        if (len > size - at) return -1;
        const uint8_t *value = packet + at;
        switch (code) {
        case 1:
            if (len != 4 || reply->has_mask) return -1;
            reply->mask = get32(value);
            reply->has_mask = 1;
            break;
        case 3:
            if (len < 4 || len % 4) return -1;
            reply->router = get32(value);
            break;
        case 6:
            if (len < 4 || len % 4) return -1;
            reply->dns = get32(value);
            break;
        case 51:
            if (len != 4 || reply->has_lease) return -1;
            reply->lease = get32(value);
            reply->has_lease = 1;
            break;
        case 53:
            if (len != 1 || reply->type) return -1;
            reply->type = value[0];
            break;
        case 54:
            if (len != 4 || reply->has_server) return -1;
            reply->server = get32(value);
            reply->has_server = 1;
            break;
        case 58:
            if (len != 4) return -1;
            reply->t1 = get32(value);
            break;
        case 59:
            if (len != 4) return -1;
            reply->t2 = get32(value);
            break;
        }
        at += len;
    }
    return ended && reply->type ? 0 : -1;
}

static int wait_reply(int socket_fd, uint32_t xid, const uint8_t mac[6],
                      uint8_t wanted, uint32_t server_id,
                      uint32_t timeout_ms, dhcp_reply_t *result)
{
    uint8_t packet[UDP_PAYLOAD_MAX];
    uint64_t started, now;
    if (uptime_ms(&started)) return -1;
    for (;;) {
        if (uptime_ms(&now)) return -1;
        if (now - started >= timeout_ms) return -3;
        udp_peer_t source;
        int size = udp_recvfrom(socket_fd, &source, packet, sizeof(packet),
                                timeout_ms - (uint32_t)(now - started));
        if (size == -3) return -3;
        if (size < 0) return -1;
        dhcp_reply_t reply;
        if (source.port != DHCP_SERVER_PORT ||
            parse_reply(packet, size, xid, mac, &reply)) continue;
        if (reply.type == DHCP_NAK && wanted == DHCP_ACK &&
            reply.has_server && reply.server == server_id) return -2;
        if (reply.type != wanted || !reply.has_server ||
            (server_id && reply.server != server_id)) continue;
        *result = reply;
        return 0;
    }
}

static int exchange(int socket_fd, uint8_t type, uint32_t xid,
                    const uint8_t mac[6], uint32_t address,
                    uint32_t server_id, dhcp_reply_t *reply)
{
    uint8_t packet[DHCP_PACKET_BYTES];
    udp_peer_t broadcast = {.ip = 0xffffffffU, .port = DHCP_SERVER_PORT};
    make_request(packet, type, xid, mac, address, server_id);
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (udp_sendto(socket_fd, &broadcast, packet, sizeof(packet)) !=
            sizeof(packet)) return -1;
        int result = wait_reply(socket_fd, xid, mac,
                                type == DHCP_DISCOVER ? DHCP_OFFER : DHCP_ACK,
                                server_id, 1000U << attempt, reply);
        if (result != -3) return result;
    }
    return -3;
}

static void print_ip(uint32_t address)
{
    printf("%u.%u.%u.%u", address >> 24, (address >> 16) & 255,
           (address >> 8) & 255, address & 255);
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("usage: dhcp\n");
        exit(1);
    }
    net_interface_info_t info;
    if (net_get_info(&info) || !info.link_up) {
        printf("dhcp: Ethernet interface unavailable\n");
        exit(1);
    }
    int socket_fd = udp_open(DHCP_CLIENT_PORT);
    if (socket_fd < 0) {
        printf("dhcp: client port busy\n");
        exit(1);
    }
    utimespec_t now;
    if (clock_gettime(&now)) {
        close(socket_fd);
        exit(1);
    }
    uint32_t xid = (uint32_t)now.tv_nsec ^ (uint32_t)now.tv_sec ^
                   ((uint32_t)info.mac[0] << 24) ^
                   ((uint32_t)info.mac[5] << 8);
    if (!xid) xid = 1;
    for (unsigned cycle = 0; cycle < 3; cycle++, xid += 0x9e3779b9U) {
        dhcp_reply_t offer, ack;
        int result = exchange(socket_fd, DHCP_DISCOVER, xid, info.mac,
                              0, 0, &offer);
        if (result || !offer.address || !offer.server ||
            !offer.has_lease || !offer.lease) {
            printf("dhcp: no usable offer (%d)\n", result);
            break;
        }
        result = exchange(socket_fd, DHCP_REQUEST, xid, info.mac,
                          offer.address, offer.server, &ack);
        if (result == -2) continue; /* Server rejected this selection. */
        if (result || ack.address != offer.address || !ack.has_mask ||
            !ack.has_lease || !ack.lease) {
            printf("dhcp: request failed (%d)\n", result);
            break;
        }
        net_ipv4_config_t config = {
            .address = ack.address,
            .netmask = ack.mask,
            .gateway = ack.router,
            .lease_seconds = ack.lease,
        };
        int conflict = net_probe_address(config.address, config.netmask);
        if (conflict > 0) {
            uint8_t decline[DHCP_PACKET_BYTES];
            udp_peer_t broadcast = {
                .ip = 0xffffffffU, .port = DHCP_SERVER_PORT
            };
            make_request(decline, DHCP_DECLINE, xid, info.mac,
                         offer.address, offer.server);
            udp_sendto(socket_fd, &broadcast, decline, sizeof(decline));
            printf("dhcp: address conflict; declined offer\n");
            continue;
        }
        if (conflict < 0 || net_set_config(&config)) {
            printf("dhcp: cannot validate or apply offered address\n");
            break;
        }
        close(socket_fd);
        printf("dhcp: address "); print_ip(config.address);
        printf(" mask "); print_ip(config.netmask);
        printf(" gateway "); print_ip(config.gateway);
        printf(" lease %u seconds\n", ack.lease);
        exit(0);
    }
    close(socket_fd);
    exit(1);
}
