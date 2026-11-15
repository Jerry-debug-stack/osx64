#include "net/net.h"
#include "const.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "fs/fs.h"
#include "mm/mm.h"
#include "task.h"
#include "view/view.h"

#define ETH_ARP  0x0806
#define ETH_IPV4 0x0800
#define IP_ICMP  1
#define IP_UDP   17
#define UDP_SOCKETS_MAX 16
#define UDP_QUEUE_DEPTH 4
#define ICMP_ECHO_REPLY 0
#define ICMP_ECHO_REQUEST 8

static net_device_t *active_device;
static uint32_t local_ip;
static uint32_t local_mask;
static uint32_t default_gateway;
static spinlock_t state_lock;
static uint32_t cached_ip;
static uint8_t cached_mac[6];
static uint8_t cache_valid;
static uint16_t next_identifier = 1;
typedef struct udp_datagram {
    udp_peer_t source;
    uint16_t length;
    uint8_t data[UDP_PAYLOAD_MAX];
} udp_datagram_t;

typedef struct udp_socket {
    uint16_t port;
    uint8_t head, count;
    udp_datagram_t queue[UDP_QUEUE_DEPTH];
} udp_socket_t;

/* Protects port registration and bounded receive queues only. Never held
 * across NIC send, allocation, yield, or access to a user page. */
static spinlock_t udp_lock;
static udp_socket_t *udp_sockets[UDP_SOCKETS_MAX];
static uint16_t next_udp_port = 49152;
static struct {
    uint8_t active;
    uint8_t answered;
    uint16_t identifier;
    uint32_t destination;
    uint64_t sent_ticks;
    uint64_t reply_ticks;
} echo;

static uint16_t be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = value >> 8;
    p[1] = value;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static uint16_t checksum(const uint8_t *data, size_t length)
{
    uint32_t sum = 0;
    while (length >= 2) {
        sum += be16(data);
        data += 2;
        length -= 2;
    }
    if (length)
        sum += (uint16_t)*data << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint32_t checksum_add(uint32_t sum, const uint8_t *data, size_t length)
{
    while (length >= 2) {
        sum += be16(data);
        data += 2;
        length -= 2;
    }
    if (length) sum += (uint16_t)*data << 8;
    return sum;
}

static uint16_t udp_checksum(uint32_t source, uint32_t destination,
                             const uint8_t *udp, size_t length)
{
    uint32_t sum = (source >> 16) + (source & 0xffff) +
                   (destination >> 16) + (destination & 0xffff) +
                   IP_UDP + length;
    sum = checksum_add(sum, udp, length);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static int mac_equal(const uint8_t *a, const uint8_t *b)
{
    for (size_t i = 0; i < 6; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int unicast_ip(uint32_t ip)
{
    uint8_t first = ip >> 24;
    return first && first != 127 && first < 224;
}

static int on_link(uint32_t ip)
{
    if (!local_ip || !local_mask || !unicast_ip(ip) || ip == local_ip ||
        (ip & local_mask) != (local_ip & local_mask))
        return 0;
    uint32_t hosts = ~local_mask;
    return hosts <= 1 || ((ip & hosts) != 0 && (ip & hosts) != hosts);
}

static int next_hop(uint32_t destination, uint32_t *hop)
{
    if (!local_ip || !unicast_ip(destination) || destination == local_ip)
        return -1;
    if ((destination & local_mask) == (local_ip & local_mask)) {
        if (!on_link(destination)) return -1;
        *hop = destination;
    } else if (default_gateway) {
        *hop = default_gateway;
    } else {
        return -1;
    }
    return 0;
}

int net_configure(uint32_t ip, uint32_t mask, uint32_t gateway)
{
    if (ip) {
        if (!unicast_ip(ip) || !mask ||
            ((~mask & ((~mask) + 1U)) != 0) ||
            (gateway && (!unicast_ip(gateway) || gateway == ip ||
                         (gateway & mask) != (ip & mask))))
            return -1;
        uint32_t hosts = ~mask;
        if (hosts > 1 && ((ip & hosts) == 0 || (ip & hosts) == hosts))
            return -1;
        if (gateway && hosts > 1 &&
            ((gateway & hosts) == 0 || (gateway & hosts) == hosts))
            return -1;
    } else if (mask || gateway) {
        return -1;
    }
    local_ip = ip;
    local_mask = mask;
    default_gateway = gateway;
    spin_lock_init(&state_lock);
    spin_lock_init(&udp_lock);
    return 0;
}

int net_is_configured(void)
{
    return local_ip != 0;
}

int net_register_device(net_device_t *device)
{
    if (!device || !device->send || !device->poll ||
        !device->link_up || active_device)
        return -1;
    active_device = device;
    wb_printf("[  NET  ] IPv4 %d.%d.%d.%d mask %d.%d.%d.%d gateway %d.%d.%d.%d MAC %x:%x:%x:%x:%x:%x\n",
              local_ip >> 24, (local_ip >> 16) & 255,
              (local_ip >> 8) & 255, local_ip & 255,
              local_mask >> 24, (local_mask >> 16) & 255,
              (local_mask >> 8) & 255, local_mask & 255,
              default_gateway >> 24, (default_gateway >> 16) & 255,
              (default_gateway >> 8) & 255, default_gateway & 255,
              device->mac[0], device->mac[1], device->mac[2],
              device->mac[3], device->mac[4], device->mac[5]);
    return 0;
}

static void ethernet_header(uint8_t *frame, const uint8_t *destination,
                            uint16_t type)
{
    memcpy(frame, destination, 6);
    memcpy(frame + 6, active_device->mac, 6);
    put16(frame + 12, type);
}

static void send_arp(uint16_t operation, const uint8_t *destination,
                     uint32_t target_ip, const uint8_t *target_mac)
{
    uint8_t frame[60] = {0};
    ethernet_header(frame, destination, ETH_ARP);
    uint8_t *arp = frame + 14;
    put16(arp, 1);
    put16(arp + 2, ETH_IPV4);
    arp[4] = 6;
    arp[5] = 4;
    put16(arp + 6, operation);
    memcpy(arp + 8, active_device->mac, 6);
    put32(arp + 14, local_ip);
    if (target_mac)
        memcpy(arp + 18, target_mac, 6);
    put32(arp + 24, target_ip);
    active_device->send(active_device->context, frame, sizeof(frame));
}

static void receive_arp(const uint8_t *frame, size_t length)
{
    if (length < 42)
        return;
    const uint8_t *arp = frame + 14;
    if (be16(arp) != 1 || be16(arp + 2) != ETH_IPV4 ||
        arp[4] != 6 || arp[5] != 4)
        return;
    uint16_t operation = be16(arp + 6);
    uint32_t sender = be32(arp + 14);
    uint32_t target = be32(arp + 24);
    if ((operation != 1 && operation != 2) || !on_link(sender) ||
        target != local_ip || !mac_equal(arp + 8, frame + 6))
        return;
    spin_lock(&state_lock);
    cached_ip = sender;
    memcpy(cached_mac, arp + 8, 6);
    cache_valid = 1;
    spin_unlock(&state_lock);
    if (operation == 1)
        send_arp(2, arp + 8, sender, arp + 8);
}

static void receive_udp(const uint8_t *ip, size_t header_bytes, size_t total)
{
    const uint8_t *udp = ip + header_bytes;
    size_t available = total - header_bytes;
    if (available < 8) return;
    size_t length = be16(udp + 4);
    if (length < 8 || length > available || length - 8 > UDP_PAYLOAD_MAX ||
        !be16(udp + 2)) return;
    uint32_t source_ip = be32(ip + 12);
    if (be16(udp + 6) && udp_checksum(source_ip, local_ip, udp, length))
        return;

    spin_lock(&udp_lock);
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++) {
        udp_socket_t *sock = udp_sockets[i];
        if (!sock || sock->port != be16(udp + 2)) continue;
        if (sock->count < UDP_QUEUE_DEPTH) {
            udp_datagram_t *packet = &sock->queue[(sock->head + sock->count) % UDP_QUEUE_DEPTH];
            packet->source.ip = source_ip;
            packet->source.port = be16(udp);
            packet->source.reserved = 0;
            packet->length = length - 8;
            memcpy(packet->data, udp + 8, packet->length);
            sock->count++;
        }
        break;
    }
    spin_unlock(&udp_lock);
}

static void receive_ipv4(const uint8_t *frame, size_t length)
{
    if (length < 14 + 20)
        return;
    const uint8_t *ip = frame + 14;
    uint8_t header_bytes = (ip[0] & 15) * 4;
    if ((ip[0] >> 4) != 4 || header_bytes < 20 ||
        length < 14U + header_bytes || checksum(ip, header_bytes) != 0)
        return;
    uint16_t total = be16(ip + 2);
    if (total < header_bytes || total > length - 14 ||
        (be16(ip + 6) & 0x3fff) != 0 ||
        be32(ip + 16) != local_ip || !unicast_ip(be32(ip + 12)))
        return;
    if (ip[9] == IP_UDP) {
        receive_udp(ip, header_bytes, total);
        return;
    }
    if (ip[9] != IP_ICMP) return;
    const uint8_t *icmp = ip + header_bytes;
    size_t icmp_bytes = total - header_bytes;
    if (icmp_bytes < 8 || icmp[1] != 0 || checksum(icmp, icmp_bytes) != 0)
        return;
    uint32_t source = be32(ip + 12);
    if (icmp[0] == ICMP_ECHO_REPLY) {
        spin_lock(&state_lock);
        if (echo.active && icmp_bytes == 16 &&
            memcmp(icmp + 8, "osx64net", 8) == 0 &&
            source == echo.destination &&
            be16(icmp + 4) == echo.identifier && be16(icmp + 6) == 1) {
            echo.reply_ticks = hpet_counter_now();
            echo.answered = 1;
        }
        spin_unlock(&state_lock);
        return;
    }
    if (icmp[0] != ICMP_ECHO_REQUEST || icmp_bytes > 1472)
        return;
    uint8_t reply[14 + 20 + 1472];
    size_t reply_bytes = 14 + 20 + icmp_bytes;
    ethernet_header(reply, frame + 6, ETH_IPV4);
    uint8_t *out_ip = reply + 14;
    memset(out_ip, 0, 20);
    out_ip[0] = 0x45;
    put16(out_ip + 2, 20 + icmp_bytes);
    put16(out_ip + 6, 0x4000); /* Do not fragment. */
    out_ip[8] = 64;
    out_ip[9] = IP_ICMP;
    put32(out_ip + 12, local_ip);
    put32(out_ip + 16, source);
    put16(out_ip + 10, checksum(out_ip, 20));
    uint8_t *out_icmp = out_ip + 20;
    memcpy(out_icmp, icmp, icmp_bytes);
    out_icmp[0] = ICMP_ECHO_REPLY;
    put16(out_icmp + 2, 0);
    put16(out_icmp + 2, checksum(out_icmp, icmp_bytes));
    active_device->send(active_device->context, reply, reply_bytes);
}

static int udp_release(inode_t *inode, file_t *file)
{
    (void)inode;
    udp_socket_t *sock = file->private_data;
    spin_lock(&udp_lock);
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (udp_sockets[i] == sock) udp_sockets[i] = NULL;
    spin_unlock(&udp_lock);
    kfree(sock);
    return 0;
}

static file_operations_t udp_file_ops = {.release = udp_release};

static udp_socket_t *udp_fd_socket(int fd)
{
    pcb_t *task = get_current();
    if (fd < 0 || fd >= NR_OPEN_DEFAULT) return NULL;
    file_t *file = task->files[fd];
    return file && file->file_ops == &udp_file_ops ? file->private_data : NULL;
}

int net_udp_open(uint16_t port)
{
    if (!active_device) return -1;
    pcb_t *task = get_current();
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->files[i]) { fd = i; break; }
    if (fd < 0) return -1;
    file_t *file = kmalloc(sizeof(*file));
    udp_socket_t *sock = kmalloc(sizeof(*sock));
    if (!file || !sock) {
        if (file) kfree(file);
        if (sock) kfree(sock);
        return -1;
    }
    memset(file, 0, sizeof(*file));
    memset(sock, 0, sizeof(*sock));
    spin_lock(&udp_lock);
    int slot = -1;
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (!udp_sockets[i] && slot < 0) slot = i;
    if (!port) {
        for (unsigned tries = 0; tries < 16384; tries++) {
            uint16_t candidate = next_udp_port++;
            if (next_udp_port < 49152) next_udp_port = 49152;
            bool used = false;
            for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
                if (udp_sockets[i] && udp_sockets[i]->port == candidate) used = true;
            if (!used) { port = candidate; break; }
        }
    }
    bool used = !port;
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (udp_sockets[i] && udp_sockets[i]->port == port) used = true;
    if (slot < 0 || used) {
        spin_unlock(&udp_lock);
        kfree(sock);
        kfree(file);
        return -1;
    }
    sock->port = port;
    udp_sockets[slot] = sock;
    spin_unlock(&udp_lock);
    file->file_ops = &udp_file_ops;
    file->private_data = sock;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->files[fd] = file;
    return fd;
}

static int resolve_mac(uint32_t destination, uint8_t mac[6])
{
    if (!active_device || !active_device->link_up(active_device->context) ||
        !on_link(destination)) return -1;
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        spin_lock(&state_lock);
        bool found = cache_valid && cached_ip == destination;
        if (found) memcpy(mac, cached_mac, 6);
        spin_unlock(&state_lock);
        if (found) return 0;
        send_arp(1, broadcast, destination, NULL);
        uint64_t started = hpet_counter_now();
        while (hpet_elapsed_ms(started, hpet_counter_now()) < 333)
            sys_yield();
    }
    spin_lock(&state_lock);
    bool found = cache_valid && cached_ip == destination;
    if (found) memcpy(mac, cached_mac, 6);
    spin_unlock(&state_lock);
    return found ? 0 : -1;
}

int net_udp_sendto(int fd, const udp_peer_t *user_peer,
                   const void *user_data, size_t length)
{
    udp_socket_t *sock = udp_fd_socket(fd);
    pcb_t *task = get_current();
    if (!sock || !user_buffer_accessible(task->cr3, user_peer,
                                        sizeof(*user_peer), false) ||
        length > UDP_PAYLOAD_MAX ||
        !user_buffer_accessible(task->cr3, user_data, length, false))
        return -1;
    udp_peer_t peer = *user_peer;
    uint32_t hop;
    if (!peer.port || next_hop(peer.ip, &hop)) return -1;
    uint8_t frame[14 + 20 + 8 + UDP_PAYLOAD_MAX] = {0};
    uint8_t *ip = frame + 14;
    uint8_t *udp = ip + 20;
    put16(udp, sock->port);
    put16(udp + 2, peer.port);
    put16(udp + 4, 8 + length);
    memcpy(udp + 8, user_data, length);
    uint16_t check = udp_checksum(local_ip, peer.ip, udp, 8 + length);
    put16(udp + 6, check ? check : 0xffff);
    ip[0] = 0x45;
    put16(ip + 2, 20 + 8 + length);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = IP_UDP;
    put32(ip + 12, local_ip);
    put32(ip + 16, peer.ip);
    put16(ip + 10, checksum(ip, 20));
    uint8_t mac[6];
    if (resolve_mac(hop, mac)) return -1;
    ethernet_header(frame, mac, ETH_IPV4);
    if (active_device->send(active_device->context, frame, 14 + 20 + 8 + length))
        return -1;
    return (int)length;
}

int net_udp_recvfrom(int fd, udp_peer_t *user_peer, void *user_data,
                     size_t capacity, uint32_t timeout_ms)
{
    udp_socket_t *sock = udp_fd_socket(fd);
    pcb_t *task = get_current();
    if (!sock || capacity > UDP_PAYLOAD_MAX || timeout_ms > 10000 ||
        !user_buffer_accessible(task->cr3, user_peer,
                                sizeof(*user_peer), true) ||
        !user_buffer_accessible(task->cr3, user_data, capacity, true))
        return -1;
    uint64_t started = hpet_counter_now();
    for (;;) {
        udp_datagram_t packet;
        bool received = false;
        spin_lock(&udp_lock);
        if (sock->count) {
            memcpy(&packet, &sock->queue[sock->head], sizeof(packet));
            sock->head = (sock->head + 1) % UDP_QUEUE_DEPTH;
            sock->count--;
            received = true;
        }
        spin_unlock(&udp_lock);
        if (received) {
            if (packet.length > capacity) return -2;
            memcpy(user_data, packet.data, packet.length);
            *user_peer = packet.source;
            return packet.length;
        }
        if (hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms)
            return -3;
        sys_yield();
    }
}

void net_receive(const uint8_t *frame, size_t length)
{
    if (!active_device || !frame || length < 14 || length > NET_ETH_FRAME_MAX)
        return;
    uint16_t type = be16(frame + 12);
    if (type == ETH_ARP)
        receive_arp(frame, length);
    else if (type == ETH_IPV4)
        receive_ipv4(frame, length);
}

void net_poll_thread(void)
{
    for (;;) {
        if (active_device)
            active_device->poll(active_device->context);
        uint64_t started = hpet_counter_now();
        unsigned interval = active_device ? 5 : 100;
        while (hpet_elapsed_ms(started, hpet_counter_now()) < interval)
            sys_yield();
    }
}

int net_ping(uint32_t destination, uint32_t timeout_ms)
{
    uint32_t hop;
    if (!active_device || !active_device->link_up(active_device->context) ||
        next_hop(destination, &hop) || !timeout_ms || timeout_ms > 10000)
        return -1;
    uint8_t mac[6];
    uint8_t have_mac = 0;
    spin_lock(&state_lock);
    if (echo.active) {
        spin_unlock(&state_lock);
        return -2;
    }
    echo.active = 1;
    echo.answered = 0;
    echo.destination = destination;
    echo.identifier = next_identifier++;
    if (cache_valid && cached_ip == hop) {
        memcpy(mac, cached_mac, 6);
        have_mac = 1;
    }
    spin_unlock(&state_lock);

    uint64_t started = hpet_counter_now();
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    for (unsigned attempt = 0; !have_mac && attempt < 3; attempt++) {
        send_arp(1, broadcast, hop, NULL);
        uint64_t retry = hpet_counter_now();
        while (hpet_elapsed_ms(retry, hpet_counter_now()) < 333 &&
               hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms) {
            sys_yield();
            spin_lock(&state_lock);
            if (cache_valid && cached_ip == hop) {
                memcpy(mac, cached_mac, 6);
                have_mac = 1;
            }
            spin_unlock(&state_lock);
            if (have_mac) break;
        }
    }
    int result = -3;
    if (have_mac &&
        hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms) {
        uint8_t frame[14 + 20 + 16] = {0};
        ethernet_header(frame, mac, ETH_IPV4);
        uint8_t *ip = frame + 14;
        ip[0] = 0x45;
        put16(ip + 2, 36);
        put16(ip + 6, 0x4000);
        ip[8] = 64;
        ip[9] = IP_ICMP;
        put32(ip + 12, local_ip);
        put32(ip + 16, destination);
        put16(ip + 10, checksum(ip, 20));
        uint8_t *icmp = ip + 20;
        icmp[0] = ICMP_ECHO_REQUEST;
        put16(icmp + 4, echo.identifier);
        put16(icmp + 6, 1);
        memcpy(icmp + 8, "osx64net", 8);
        put16(icmp + 2, checksum(icmp, 16));
        spin_lock(&state_lock);
        echo.sent_ticks = hpet_counter_now();
        spin_unlock(&state_lock);
        result = -5;
        if (active_device->send(active_device->context, frame, sizeof(frame)) == 0) {
            result = -4;
            while (hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms) {
                sys_yield();
                spin_lock(&state_lock);
                if (echo.answered) {
                    result = (int)hpet_elapsed_ms(echo.sent_ticks,
                                                  echo.reply_ticks);
                }
                spin_unlock(&state_lock);
                if (result >= 0) break;
            }
        }
    }
    spin_lock(&state_lock);
    echo.active = 0;
    spin_unlock(&state_lock);
    return result;
}
