#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "uenv.h"
#include "usignal.h"
#include "network_control.h"

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_DECLINE 4
#define DHCP_ACK 5
#define DHCP_NAK 6
#define DHCP_PACKET_BYTES 300
#define DHCP_RETRY_MS 3000
#define DHCP_CHECK_MS 10000

/* Internal exchange results. Keep these separate from the UDP syscall ABI:
 * -2 means a DHCP NAK here, but an oversized datagram to udp_recvfrom. */
enum dhcp_exchange_result {
    DHCP_EXCHANGE_ERROR = -1,
    DHCP_EXCHANGE_NAK = -2,
    DHCP_EXCHANGE_TIMEOUT = -3,
    DHCP_EXCHANGE_OK = 0,
};

typedef struct dhcp_reply {
    /* Parsed address, timers and presence bits from one DHCP reply. */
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
    uint8_t has_router;
    uint8_t has_dns;
    uint8_t has_lease;
    uint8_t has_server;
    uint8_t has_t1;
    uint8_t has_t2;
} dhcp_reply_t;

typedef struct dhcp_lease {
    /* Committed interface configuration and monotonic lease deadlines. */
    net_ipv4_config_t config;
    uint32_t server;
    uint64_t t1_ms, t2_ms, expiry_ms;
} dhcp_lease_t;

static int managed_parent;
static uint32_t dns_override;
static uint32_t interface_index = 1;

static int parse_ip(const char *text, uint32_t *out)
{
    uint32_t parts[4] = {0};
    int field = 0, digits = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text == '.') {
            if (!digits || field == 3)
                return -1;
            field++;
            digits = 0;
        } else if (*text >= '0' && *text <= '9') {
            if (++digits > 3)
                return -1;
            parts[field] = parts[field] * 10 + *text - '0';
            if (parts[field] > 255)
                return -1;
        } else
            return -1;
    }
    if (field != 3 || !digits)
        return -1;
    *out = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3];
    return 0;
}

static int owner_alive(void)
{
    if (!managed_parent)
        return 1;
    return getppid() == managed_parent;
}

static int report_lease(unsigned operation, const net_ipv4_config_t *config)
{
    net_request_t request = {0};
    request.operation = operation;
    request.ifindex = interface_index;
    if (config)
        request.lease = *config;
    return net_request_submit(&request);
}

static int parse_index(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 100)
            return -1;
        value = value * 10 + *text - '0';
    }
    if (!value || value > NET_IF_ADDRESS_CAP)
        return -1;
    *out = value;
    return 0;
}

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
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
    if (clock_getmonotonic(&now))
        return -1;
    *value = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return 0;
}

static void option(uint8_t *packet, unsigned *at, uint8_t code, const uint8_t *value,
                   uint8_t length)
{
    packet[(*at)++] = code;
    packet[(*at)++] = length;
    memcpy(packet + *at, value, length);
    *at += length;
}

static void make_request(uint8_t packet[DHCP_PACKET_BYTES], uint8_t type, uint32_t xid,
                         const uint8_t mac[6], uint32_t address, uint32_t server,
                         uint32_t current_address)
{
    static const uint8_t parameters[] = {1, 3, 6, 51, 58, 59};
    memset(packet, 0, DHCP_PACKET_BYTES);
    packet[0] = 1; /* BOOTREQUEST over Ethernet. */
    packet[1] = 1;
    packet[2] = 6;
    put32(packet + 4, xid);
    packet[10] = current_address ? 0 : 0x80;
    put32(packet + 12, current_address); /* ciaddr in RENEWING/REBINDING. */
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
    if (type != DHCP_DECLINE)
        option(packet, &at, 55, parameters, sizeof(parameters));
    if (type == DHCP_DECLINE || (type == DHCP_REQUEST && !current_address)) {
        uint8_t ip[4], id[4];
        put32(ip, address);
        put32(id, server);
        option(packet, &at, 50, ip, sizeof(ip));
        option(packet, &at, 54, id, sizeof(id));
    }
    packet[at] = 255;
}

static int parse_reply(const uint8_t *packet, int size, uint32_t xid, const uint8_t mac[6],
                       dhcp_reply_t *reply)
{
    if (size < 241 || packet[0] != 2 || packet[1] != 1 || packet[2] != 6 ||
        get32(packet + 4) != xid || memcmp(packet + 28, mac, 6) ||
        get32(packet + 236) != 0x63825363U)
        return -1;
    memset(reply, 0, sizeof(*reply));
    reply->address = get32(packet + 16);
    bool ended = false;
    for (int at = 240; at < size;) {
        uint8_t code = packet[at++];
        if (code == 0)
            continue;
        if (code == 255) {
            ended = true;
            break;
        }
        if (at == size)
            return -1;
        uint8_t len = packet[at++];
        if (len > size - at)
            return -1;
        const uint8_t *value = packet + at;
        switch (code) {
            case 1:
                if (len != 4 || reply->has_mask)
                    return -1;
                reply->mask = get32(value);
                reply->has_mask = 1;
                break;
            case 3:
                if (len < 4 || len % 4)
                    return -1;
                reply->router = get32(value);
                reply->has_router = 1;
                break;
            case 6:
                if (len < 4 || len % 4)
                    return -1;
                reply->dns = get32(value);
                reply->has_dns = 1;
                break;
            case 51:
                if (len != 4 || reply->has_lease)
                    return -1;
                reply->lease = get32(value);
                reply->has_lease = 1;
                break;
            case 53:
                if (len != 1 || reply->type)
                    return -1;
                reply->type = value[0];
                break;
            case 54:
                if (len != 4 || reply->has_server)
                    return -1;
                reply->server = get32(value);
                reply->has_server = 1;
                break;
            case 58:
                if (len != 4)
                    return -1;
                reply->t1 = get32(value);
                reply->has_t1 = 1;
                break;
            case 59:
                if (len != 4)
                    return -1;
                reply->t2 = get32(value);
                reply->has_t2 = 1;
                break;
        }
        at += len;
    }
    return ended && reply->type ? 0 : -1;
}

static int wait_reply(int socket_fd, uint32_t xid, const uint8_t mac[6], uint8_t wanted,
                      uint32_t server_id, uint32_t timeout_ms, dhcp_reply_t *result)
{
    uint8_t packet[UDP_SINGLE_FRAME_PAYLOAD_MAX];
    uint64_t started, now;
    if (uptime_ms(&started))
        return DHCP_EXCHANGE_ERROR;
    for (;;) {
        if (uptime_ms(&now))
            return DHCP_EXCHANGE_ERROR;
        if (now - started >= timeout_ms)
            return DHCP_EXCHANGE_TIMEOUT;
        udp_peer_t source;
        int size = udp_recvfrom(socket_fd, &source, packet, sizeof(packet),
                                timeout_ms - (uint32_t)(now - started));
        if (size == NET_ERR_TIMEOUT)
            return DHCP_EXCHANGE_TIMEOUT;
        if (size < 0)
            return DHCP_EXCHANGE_ERROR;
        dhcp_reply_t reply;
        if (source.port != DHCP_SERVER_PORT || parse_reply(packet, size, xid, mac, &reply))
            continue;
        if (reply.type == DHCP_NAK && wanted == DHCP_ACK && reply.has_server &&
            (!server_id || reply.server == server_id))
            return DHCP_EXCHANGE_NAK;
        if (reply.type != wanted || !reply.has_server || (server_id && reply.server != server_id))
            continue;
        *result = reply;
        return DHCP_EXCHANGE_OK;
    }
}

static int exchange(int socket_fd, uint8_t type, uint32_t xid, const uint8_t mac[6],
                    uint32_t address, uint32_t server_id, dhcp_reply_t *reply,
                    uint64_t *request_sent_ms)
{
    uint8_t packet[DHCP_PACKET_BYTES];
    udp_peer_t broadcast = {
        .ip = 0xffffffffU, .port = DHCP_SERVER_PORT, .reserved = UDP_SEND_SOURCE_ZERO};
    make_request(packet, type, xid, mac, address, server_id, 0);
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (request_sent_ms && uptime_ms(request_sent_ms))
            return DHCP_EXCHANGE_ERROR;
        if (udp_sendto(socket_fd, &broadcast, packet, sizeof(packet)) != sizeof(packet))
            return DHCP_EXCHANGE_ERROR;
        int result = wait_reply(socket_fd, xid, mac, type == DHCP_DISCOVER ? DHCP_OFFER : DHCP_ACK,
                                server_id, 1000U << attempt, reply);
        if (result != DHCP_EXCHANGE_TIMEOUT)
            return result;
    }
    return DHCP_EXCHANGE_TIMEOUT;
}

static void print_ip(uint32_t address)
{
    printf("%u.%u.%u.%u", address >> 24, (address >> 16) & 255, (address >> 8) & 255,
           address & 255);
}

static void print_lease(const dhcp_lease_t *lease, const char *verb)
{
    printf("dhcp: %s ", verb);
    print_ip(lease->config.address);
    printf(" mask ");
    print_ip(lease->config.netmask);
    printf(" gateway ");
    print_ip(lease->config.gateway);
    printf(" dns ");
    print_ip(lease->config.dns);
    printf(" lease %u seconds\n", lease->config.lease_seconds);
}

static int bind_reply(const dhcp_reply_t *ack, const dhcp_lease_t *old, uint64_t sent_ms,
                      dhcp_lease_t *lease)
{
    uint64_t now;
    if (uptime_ms(&now) || !ack->address || !ack->has_lease || !ack->lease ||
        (old && ack->address != old->config.address) || (!old && !ack->has_mask))
        return -1;
    uint64_t duration = (uint64_t)ack->lease * 1000;
    if (now < sent_ms || now - sent_ms >= duration)
        return -1;
    net_ipv4_config_t config = old ? old->config : (net_ipv4_config_t){0};
    config.address = ack->address;
    if (ack->has_mask)
        config.netmask = ack->mask;
    if (ack->has_router)
        config.gateway = ack->router;
    if (ack->has_dns)
        config.dns = ack->dns;
    if (dns_override)
        config.dns = dns_override;
    uint64_t remaining = (duration - (now - sent_ms)) / 1000;
    if (!remaining)
        return -1;
    config.lease_seconds = ack->lease == UINT32_MAX ? UINT32_MAX : (uint32_t)remaining;
    if (!owner_alive() || report_lease(NET_REQ_DHCP_LEASE, &config))
        return -1;

    uint64_t t1 = ack->has_t1 ? (uint64_t)ack->t1 * 1000 : duration / 2;
    uint64_t t2 = ack->has_t2 ? (uint64_t)ack->t2 * 1000 : duration * 7 / 8;
    if (!t1 || t1 >= t2 || t2 >= duration) {
        t1 = duration / 2;
        t2 = duration * 7 / 8;
    }
    *lease = (dhcp_lease_t){
        .config = config,
        .server = ack->server,
        .t1_ms = sent_ms + t1,
        .t2_ms = sent_ms + t2,
        /* Match the conservative whole-second lifetime applied in kernel. */
        .expiry_ms = now + remaining * 1000,
    };
    return 0;
}

static int acquire(int socket_fd, const uint8_t mac[6], uint32_t *xid, dhcp_lease_t *lease)
{
    for (unsigned cycle = 0; cycle < 3; cycle++, *xid += 0x9e3779b9U) {
        dhcp_reply_t offer, ack;
        int result = exchange(socket_fd, DHCP_DISCOVER, *xid, mac, 0, 0, &offer, NULL);
        if (result || !offer.address || !offer.server || !offer.has_lease || !offer.lease)
            return -1;
        uint64_t sent_ms;
        result = exchange(socket_fd, DHCP_REQUEST, *xid, mac, offer.address, offer.server, &ack,
                          &sent_ms);
        if (result == DHCP_EXCHANGE_NAK)
            continue;
        if (result || ack.address != offer.address)
            return -1;
        int conflict = net_probe_address_if(interface_index, ack.address, ack.mask);
        if (conflict == NET_PROBE_CONFLICT) {
            uint8_t decline[DHCP_PACKET_BYTES];
            udp_peer_t broadcast = {
                .ip = 0xffffffffU, .port = DHCP_SERVER_PORT, .reserved = UDP_SEND_SOURCE_ZERO};
            make_request(decline, DHCP_DECLINE, *xid, mac, offer.address, offer.server, 0);
            udp_sendto(socket_fd, &broadcast, decline, sizeof(decline));
            printf("dhcp: address conflict; declined offer\n");
            continue;
        }
        if (conflict != NET_PROBE_AVAILABLE || bind_reply(&ack, NULL, sent_ms, lease))
            return -1;
        return 0;
    }
    return -1;
}

static int renew(int socket_fd, const uint8_t mac[6], uint32_t xid, const dhcp_lease_t *lease,
                 bool rebind, dhcp_lease_t *updated)
{
    uint8_t packet[DHCP_PACKET_BYTES];
    udp_peer_t server = {.ip = rebind ? 0xffffffffU : lease->server, .port = DHCP_SERVER_PORT};
    make_request(packet, DHCP_REQUEST, xid, mac, 0, 0, lease->config.address);
    uint64_t sent_ms;
    if (uptime_ms(&sent_ms) ||
        udp_sendto(socket_fd, &server, packet, sizeof(packet)) != sizeof(packet))
        return -1;
    dhcp_reply_t ack;
    int result =
        wait_reply(socket_fd, xid, mac, DHCP_ACK, rebind ? 0 : lease->server, DHCP_RETRY_MS, &ack);
    if (result)
        return result;
    return bind_reply(&ack, lease, sent_ms, updated);
}

static int sleep_until(uint64_t deadline)
{
    uint64_t now;
    if (uptime_ms(&now))
        return -1;
    if (now >= deadline)
        return 0;
    uint64_t delay = deadline - now;
    return sleep_ms(delay > DHCP_CHECK_MS ? DHCP_CHECK_MS : (uint32_t)delay);
}

static void manage_lease(int socket_fd, const uint8_t mac[6], uint32_t xid, dhcp_lease_t lease)
{
    uint64_t next_request = lease.t1_ms;
    for (;;) {
        uint64_t now;
        net_if_info_t info;
        if (!owner_alive())
            break;
        if (uptime_ms(&now) || net_if_get(interface_index, &info))
            break;
        if (info.config.address_count && info.config.addresses[0].address == lease.config.address &&
            !info.config.addresses[0].lease_seconds)
            break;
        if (now >= lease.expiry_ms) {
            if (owner_alive())
                (void)report_lease(NET_REQ_DHCP_EXPIRE, NULL);
            printf("dhcp: lease expired; requesting a new address\n");
            for (;;) {
                if (!owner_alive() || net_if_get(interface_index, &info))
                    goto done;
                if (info.link_up && !acquire(socket_fd, mac, &xid, &lease)) {
                    print_lease(&lease, "reacquired");
                    next_request = lease.t1_ms;
                    break;
                }
                if (sleep_ms(DHCP_CHECK_MS))
                    goto done;
            }
            continue;
        }
        /* A manual mode switch or another lease owner supersedes us. */
        if (!info.config.address_count ||
            info.config.addresses[0].address != lease.config.address ||
            !info.config.addresses[0].lease_seconds)
            break;
        if (now < next_request) {
            uint64_t until = next_request < lease.expiry_ms ? next_request : lease.expiry_ms;
            if (sleep_until(until))
                break;
            continue;
        }
        bool rebind = now >= lease.t2_ms;
        dhcp_lease_t updated;
        int result = renew(socket_fd, mac, ++xid, &lease, rebind, &updated);
        if (!result) {
            lease = updated;
            next_request = lease.t1_ms;
            print_lease(&lease, "renewed");
            continue;
        }
        if (result == DHCP_EXCHANGE_NAK) {
            if (owner_alive())
                (void)report_lease(NET_REQ_DHCP_EXPIRE, NULL);
            lease.expiry_ms = 0;
            continue;
        }
        if (uptime_ms(&now))
            break;
        uint64_t boundary = rebind ? lease.expiry_ms : lease.t2_ms;
        uint64_t remaining = boundary > now ? boundary - now : 0;
        uint64_t delay = remaining / 2;
        if (delay < 60000)
            delay = 60000;
        next_request = now + delay < boundary ? now + delay : boundary;
    }
done:
    close(socket_fd);
}

static int publish_ready(void)
{
    const char *path = getenv("SERVICE_READY_FILE");
    if (!path || !*path)
        return 0;
    char temporary[256];
    if (u_format(temporary, sizeof(temporary), "%s.tmp.%d", path, getpid()) >= sizeof(temporary))
        return -1;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        return -1;
    if (close(fd) != 0 || rename(temporary, path) != 0) {
        unlink(temporary);
        return -1;
    }
    return 0;
}

int main(char *argv[])
{
    int foreground = 0;
    if (argv && argv[0] && !strcmp(argv[0], "--foreground") && !argv[1])
        foreground = 1;
    else if (argv && argv[0] && !strcmp(argv[0], "--managed") && argv[1] &&
             !parse_index(argv[1], &interface_index) &&
             (!argv[2] || (!argv[3] && !parse_ip(argv[2], &dns_override) && dns_override))) {
        foreground = 1;
        managed_parent = getppid();
        if (managed_parent <= 1)
            exit(1);
    } else if (argv && argv[0]) {
        dprintf(2, "usage: dhcp [--foreground|--managed IFINDEX [DNS]]\n");
        exit(2);
    }
    net_if_info_t info;
    if (net_if_get(interface_index, &info) || !info.link_up) {
        dprintf(2, "dhcp: Ethernet interface unavailable\n");
        exit(1);
    }
    int socket_fd = udp_open_bound(DHCP_CLIENT_PORT, 0, interface_index, 0);
    if (socket_fd < 0) {
        dprintf(2, "dhcp: client port busy\n");
        exit(1);
    }
    utimespec_t now;
    if (clock_getmonotonic(&now)) {
        close(socket_fd);
        exit(1);
    }
    uint32_t xid = (uint32_t)now.tv_nsec ^ (uint32_t)now.tv_sec ^ ((uint32_t)info.mac[0] << 24) ^
                   ((uint32_t)info.mac[5] << 8);
    if (!xid)
        xid = 1;
    dhcp_lease_t lease;
    if (acquire(socket_fd, info.mac, &xid, &lease)) {
        printf("dhcp: no usable lease\n");
        close(socket_fd);
        exit(1);
    }
    print_lease(&lease, "address");
    if (foreground) {
        if (publish_ready() != 0) {
            printf("dhcp: could not publish service readiness\n");
            close(socket_fd);
            exit(1);
        }
        manage_lease(socket_fd, info.mac, xid, lease);
        exit(0);
    }
    if (lease.config.lease_seconds == UINT32_MAX) {
        close(socket_fd);
        exit(0);
    }
    int child = fork();
    if (child < 0) {
        printf("dhcp: renewal process could not start\n");
        close(socket_fd);
        exit(1);
    }
    if (child > 0) {
        close(socket_fd);
        printf("dhcp: renewal process %d; log /run/dhcp.log\n", child);
        exit(0);
    }
    int log = open("/run/dhcp.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log >= 0) {
        dup2(log, 1);
        dup2(log, 2);
        if (log > 2)
            close(log);
    } else {
        close(1);
        close(2);
    }
    close(0);
    manage_lease(socket_fd, info.mac, xid, lease);
    exit(0);
}
