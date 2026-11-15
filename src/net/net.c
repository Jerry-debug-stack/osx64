#include "net/net.h"
#include "const.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "view/view.h"

#define ETH_ARP  0x0806
#define ETH_IPV4 0x0800
#define IP_ICMP  1
#define ICMP_ECHO_REPLY 0
#define ICMP_ECHO_REQUEST 8

static net_device_t *active_device;
static uint32_t local_ip;
static spinlock_t state_lock;
static uint32_t cached_ip;
static uint8_t cached_mac[6];
static uint8_t cache_valid;
static uint16_t next_identifier = 1;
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

static int mac_equal(const uint8_t *a, const uint8_t *b)
{
    for (size_t i = 0; i < 6; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int same_subnet(uint32_t ip)
{
    /* This first stage has a fixed /24 directly connected route only. */
    return (ip & 0xffffff00U) == (local_ip & 0xffffff00U) &&
           ip != local_ip && (ip & 255) != 0 && (ip & 255) != 255;
}

void net_configure(uint32_t ip)
{
    local_ip = ip;
    spin_lock_init(&state_lock);
}

int net_is_configured(void)
{
    return local_ip != 0;
}

int net_register_device(net_device_t *device)
{
    if (!local_ip || !device || !device->send || !device->poll ||
        !device->link_up || active_device)
        return -1;
    active_device = device;
    wb_printf("[  NET  ] IPv4 %d.%d.%d.%d/24 MAC %x:%x:%x:%x:%x:%x\n",
              (local_ip >> 24) & 255, (local_ip >> 16) & 255,
              (local_ip >> 8) & 255, local_ip & 255,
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
    if ((operation != 1 && operation != 2) || !same_subnet(sender) ||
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
        (be16(ip + 6) & 0x3fff) != 0 || ip[9] != IP_ICMP ||
        be32(ip + 16) != local_ip || !same_subnet(be32(ip + 12)))
        return;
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
    if (!active_device || !active_device->link_up(active_device->context) ||
        !same_subnet(destination) || !timeout_ms || timeout_ms > 10000)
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
    if (cache_valid && cached_ip == destination) {
        memcpy(mac, cached_mac, 6);
        have_mac = 1;
    }
    spin_unlock(&state_lock);

    uint64_t started = hpet_counter_now();
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    for (unsigned attempt = 0; !have_mac && attempt < 3; attempt++) {
        send_arp(1, broadcast, destination, NULL);
        uint64_t retry = hpet_counter_now();
        while (hpet_elapsed_ms(retry, hpet_counter_now()) < 333 &&
               hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms) {
            sys_yield();
            spin_lock(&state_lock);
            if (cache_valid && cached_ip == destination) {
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
