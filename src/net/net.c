#include "net/net.h"
#include "net/limits.h"
#include "net/ipv4_frag.h"
#include "const.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "lib/irq_event.h"
#include "fs/poll.h"
#include "upoll.h"
#include "usocket.h"
#include "fs/fs.h"
#include "mm/mm.h"
#include "task.h"
#include "view/view.h"

#define ETH_ARP  0x0806
#define ETH_IPV4 0x0800
#define IP_ICMP  1
#define IP_TCP   6
#define IP_UDP   17
#define IP_OPTION_LSRR 131
#define IP_OPTION_SSRR 137
#define IPV4_INTERFACE_MTU (NET_ETH_FRAME_MAX - 14U)
#define UDP_ICMP_MATCH_MS 30000
#define UDP_PMTU_LIFETIME_MS 600000
#define ARP_CACHE_LIFETIME_MS 60000
#define ARP_REQUEST_INTERVAL_MS 1000
#define REDIRECT_LIFETIME_MS 300000
#define NET_CONTROL_QUEUE_LIFETIME_MS 100
#define ICMP_ECHO_REPLY 0
#define ICMP_ECHO_REQUEST 8
#define ICMP_DEST_UNREACHABLE 3
#define ICMP_TIME_EXCEEDED 11
#define ICMP_PARAMETER_PROBLEM 12
#define ICMP_REDIRECT 5
#define ICMP_PROTOCOL_UNREACHABLE 2
#define ICMP_PORT_UNREACHABLE 3
#define ICMP_FRAGMENTATION_NEEDED 4
#define ICMP_REASSEMBLY_TIMEOUT 1
#define ICMP_ERROR_INTERVAL_MS 100
/* Accepted writes are retained until ACKed; each call remains limited to
 * TCP_SEND_MAX, while the connection can keep a larger flight in memory. */
#define TCP_RECEIVE_SCALE 2U
#define TCP_UNSCALED_WINDOW 65535U
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10
#define TCP_URG 0x20
#define TCP_OPT_SACK_PERMITTED 4
#define TCP_OPT_SACK 5
#define TCP_SACK_MAX_BLOCKS 4
#define TCP_CWND_MAX TCP_TX_BUFFER_BYTES
#define TCP_RTO_MIN_MS NET_TCP_FAILURE_TIMEOUT_MIN_MS
#define TCP_RTO_MAX_MS 60000
#define TCP_SWS_OVERRIDE_MS 200
#define TCP_RX_UPDATE_THRESHOLD TCP_MSS_MAX
#define TCP_DATA_FAILURE_MS NET_TCP_FAILURE_TIMEOUT_DEFAULT_MS
#define TCP_SYN_FAILURE_MS NET_TCP_SYN_RETRY_CEILING_MS
#define TCP_FIN_WAIT2_ORPHAN_MS 60000
#define TCP_TIME_WAIT_MS 240000

_Static_assert((TCP_TX_BUFFER_BYTES & (TCP_TX_BUFFER_BYTES - 1U)) == 0,
               "TCP send buffer must be a power of two for SACK indexing");

static net_device_t *active_device;
static net_device_t *devices;
static uint32_t device_count;
static irq_event_t net_event;
static uint8_t net_event_ready;
static irq_event_t tcp_event;
static uint8_t tcp_event_ready;
static irq_event_t udp_event;
static uint8_t udp_event_ready;
typedef struct net_control_frame {
    uint8_t bytes[NET_ETH_FRAME_MAX];
    uint16_t length;
    uint32_t generation;
    uint64_t queued_at;
} net_control_frame_t;
typedef struct net_control_ring {
    net_control_frame_t frames[NET_CONTROL_QUEUE_DEPTH];
    uint8_t head, count;
} net_control_ring_t;
/* A busy TX ring on one NIC must not consume another NIC's control slots. */
static net_control_ring_t control_queues[NET_INTERFACES_MAX];
static spinlock_t control_lock;
static spinlock_t state_lock;
/* Interface slots have stable indices for the lifetime of the boot. The
 * first slot also retains the original boot command-line configuration. */
typedef struct net_if_state {
    net_device_t *device;
    net_ipv4_config_t primary;
    net_if_address_t aliases[NET_ADDRESSES_PER_INTERFACE - 1];
    net_if_route_t routes[NET_ROUTES_PER_INTERFACE];
    uint8_t alias_count, route_count;
    uint32_t generation;
    uint64_t lease_started;
    int previous_link;
    int link_state;
} net_if_state_t;
static net_if_state_t ifaces[NET_INTERFACES_MAX];
#define primary_config (ifaces[0].primary)
#define config_generation (ifaces[0].generation)
#define primary_lease_started (ifaces[0].lease_started)
typedef struct arp_entry {
    uint32_t ip;
    uint32_t ifindex;
    uint8_t mac[6];
    uint8_t valid;
    uint64_t learned_at;
    uint64_t requested_at;
    uint8_t requested;
} arp_entry_t;

/* state_lock protects both address mappings and the request rate limit. */
static arp_entry_t arp_cache[ARP_CACHE_ENTRIES];
typedef struct redirect_route {
    uint32_t destination, gateway, generation;
    uint64_t learned_at;
} redirect_route_t;
/* A Network Redirect also changes only the quoted host's route. */
static redirect_route_t redirect_routes[REDIRECT_ROUTES];
static struct {
    uint32_t address;
    uint32_t ifindex;
    uint8_t active;
    uint8_t conflict;
} probe;
static uint16_t next_identifier = 1;
static uint64_t last_icmp_error;
static uint8_t icmp_error_sent;
typedef struct udp_datagram {
    /* Queue entries and readers each own one reference until consumed. */
    atomic_t refs;
    udp_peer_t source;
    uint32_t generation;
    uint16_t length;
    uint8_t data[];
} udp_datagram_t;

typedef struct udp_sent {
    uint32_t destination, generation;
    uint16_t destination_port, ip_id;
    uint64_t sent_at;
    uint8_t valid, reported, reported_type, reported_code;
    uint16_t reported_mtu;
} udp_sent_t;

typedef struct udp_socket {
    uint16_t port;
    uint8_t reuse;
    uint32_t bound_ifindex, bound_address;
    uint8_t head, count;
    uint8_t sent_next, error_head, error_count, error_valid;
    udp_sent_t sent[UDP_SENT_HISTORY];
    net_icmp_error_t errors[UDP_ERROR_QUEUE_DEPTH];
    net_icmp_error_t last_error;
    udp_datagram_t *queue[UDP_QUEUE_DEPTH];
} udp_socket_t;

/* Protects port registration and bounded receive queues only. Never held
 * across NIC send, allocation, yield, or access to a user page. */
static spinlock_t udp_lock;
static udp_socket_t *udp_sockets[UDP_SOCKETS_MAX];
typedef struct udp_path_mtu {
    uint32_t destination, generation;
    uint16_t mtu;
    uint64_t learned_at;
} udp_path_mtu_t;
/* ICMP matches a recent UDP send before this estimate is changed. A network
 * configuration generation change or expiry makes the old value invisible. */
static udp_path_mtu_t udp_path_mtus[UDP_PMTU_CACHE_ENTRIES];
static uint16_t next_udp_port = 49152;
typedef enum tcp_state {
    TCP_LISTEN, TCP_SYN_RECEIVED, TCP_SYN_SENT, TCP_ESTABLISHED, TCP_CLOSE_WAIT,
    TCP_FIN_WAIT, TCP_CLOSED
} tcp_state_t;

typedef struct tcp_tx_state {
    uint8_t *data;
    uint8_t *sack_bitmap, *retransmit_bitmap;
    size_t length, sent;
    uint32_t base, observed_una, probe_interval, sack_highest;
    uint64_t timer_started, zero_window_started, sws_started;
    uint64_t last_progress_at, last_reply_at;
} tcp_tx_state_t;

typedef struct tcp_socket {
    uint32_t local_ip, remote_ip, generation;
    uint16_t local_port, remote_port, remote_mss;
    uint32_t remote_window, max_window;
    uint8_t send_window_scale, receive_window_scale;
    uint8_t remote_mac[6];
    uint32_t snd_una, snd_nxt, rcv_nxt, snd_up, rcv_up;
    uint32_t rcv_adv_right;
    uint32_t sack_recent;
    uint32_t recover_seq;
    uint32_t sack_rescue_after;
    uint32_t snd_wl1, snd_wl2;
    uint32_t srtt_ms, rttvar_ms, rto_ms, rtt_seq;
    uint32_t cwnd, ssthresh, ca_acked;
    uint32_t data_failure_ms;
    uint32_t rto_retries, r1_warnings;
    uint64_t rtt_sent_at;
    uint64_t last_data_activity_at;
    uint64_t rcv_update_pending_at;
    tcp_state_t state;
    /* sending: 2 while the network thread owns accepted bytes. */
    uint8_t sending, tx_busy, releasing;
    uint8_t fin_acked, peer_fin, active_closer, graceful_close;
    uint8_t reset, error_valid, icmp_hard, failure_reason, no_delay;
    uint8_t snd_up_valid, rcv_up_valid;
    uint8_t rtt_valid, rtt_pending, syn_retransmitted;
    uint8_t sack_permitted;
    uint8_t duplicate_acks, limited_transmit, fast_recovery;
    uint8_t fast_retransmit_pending;
    uint8_t fast_retransmit_forced;
    uint8_t sack_recovery_active;
    uint8_t sack_rescue_sent;
    net_icmp_error_t last_error;
    int32_t local_error; /* Original background data transmission failure. */
    /* Preallocated so packet reception never allocates under tcp_lock. */
    struct tcp_socket *pending[TCP_LISTEN_BACKLOG];
    uint64_t handshake_started, syn_last_sent_at;
    uint32_t rx_head, rx_count;
    uint8_t rx_pending[TCP_RECEIVE_BYTES / 8];
    uint32_t rx_fin_seq;
    uint8_t rx_fin_pending;
    tcp_tx_state_t tx;
    uint8_t rx[TCP_RECEIVE_BYTES];
    uint32_t posix_recv_ms, posix_send_ms;
    uint32_t async_next_hop;
    net_ipv4_config_t async_config;
    uint8_t posix_read_closed, posix_async_connect, async_mac_ready;
    uint8_t posix_error_taken;
} tcp_socket_t;

typedef struct posix_socket {
    uint8_t type, reuse, nodelay, bound;
    uint32_t local_address;
    uint16_t local_port;
    udp_peer_t peer;
    uint32_t recv_ms, send_ms;
    void *native;
} posix_socket_t;
static file_operations_t posix_socket_ops;
static spinlock_t tcp_lock;
/* Unconnected TCP bind reservations; established/listening sockets are
 * represented by tcp_sockets instead. Protected by tcp_lock. */
static posix_socket_t *tcp_bound[TCP_SOCKETS_MAX];

static bool tcp_bound_conflict(uint16_t port, uint32_t address,
                               const posix_socket_t *owner)
{
    if (!port) return false;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        posix_socket_t *other = tcp_bound[i];
        if (other && other != owner && other->local_port == port &&
            (!address || !other->local_address ||
             address == other->local_address)) return true;
    }
    return false;
}

static void tcp_bound_remove(posix_socket_t *owner)
{
    spin_lock(&tcp_lock);
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
        if (tcp_bound[i] == owner) tcp_bound[i] = NULL;
    spin_unlock(&tcp_lock);
}

/* Slots and TCP control blocks. Packet reception only mutates them here;
 * neither network sends nor user-page access occurs with this lock held. */
static tcp_socket_t *tcp_sockets[TCP_SOCKETS_MAX];
typedef struct tcp_time_wait {
    uint32_t local_ip, remote_ip, generation;
    uint32_t snd_nxt, rcv_nxt;
    uint16_t local_port, remote_port;
    uint64_t started_at;
    uint8_t valid;
} tcp_time_wait_t;
static tcp_time_wait_t tcp_time_wait[TCP_TIME_WAIT_SLOTS];
/* These compact records cannot consume the eight active socket slots.
 * When full, the oldest record is evicted so new server requests proceed. */
static tcp_time_wait_t tcp_fin_wait2[TCP_FIN_WAIT2_SLOTS];
static uint16_t next_tcp_port = 49152;
static struct {
    uint8_t active;
    uint8_t answered;
    uint8_t error;
    uint16_t identifier;
    uint32_t destination;
    uint32_t generation;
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

/* Policy hooks are deliberately accept-only until rule storage and a
 * privilege model exist. They are called after IPv4 validation and before
 * local delivery / NIC transmission, respectively. */
static bool firewall_allow_ingress(uint32_t ifindex, const uint8_t *ip,
                                   size_t bytes)
{
    (void)ifindex; (void)ip; (void)bytes;
    return true;
}

static bool firewall_allow_egress(uint32_t ifindex, const uint8_t *frame,
                                  size_t bytes)
{
    (void)ifindex; (void)frame; (void)bytes;
    return true;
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

static uint16_t tcp_checksum(uint32_t source, uint32_t destination,
                             const uint8_t *tcp, size_t length)
{
    uint32_t sum = (source >> 16) + (source & 0xffff) +
                   (destination >> 16) + (destination & 0xffff) +
                   IP_TCP + length;
    sum = checksum_add(sum, tcp, length);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static bool tcp_tx_bit(const uint8_t *bitmap, uint32_t sequence)
{
    uint32_t bit = sequence & (TCP_TX_BUFFER_BYTES - 1U);
    return (bitmap[bit >> 3] & (1U << (bit & 7))) != 0;
}

static void tcp_tx_bitmap_fill(uint8_t *bitmap, uint32_t sequence,
                               size_t length, bool value)
{
    while (length && (sequence & 7U)) {
        uint32_t bit = sequence & (TCP_TX_BUFFER_BYTES - 1U);
        uint8_t mask = 1U << (bit & 7);
        if (value) bitmap[bit >> 3] |= mask;
        else bitmap[bit >> 3] &= (uint8_t)~mask;
        sequence++;
        length--;
    }
    while (length >= 8) {
        size_t at = (sequence & (TCP_TX_BUFFER_BYTES - 1U)) >> 3;
        size_t bytes = length >> 3;
        if (bytes > TCP_TX_BITMAP_BYTES - at)
            bytes = TCP_TX_BITMAP_BYTES - at;
        memset(bitmap + at, value ? 0xff : 0, bytes);
        sequence += (uint32_t)(bytes << 3);
        length -= bytes << 3;
    }
    while (length) {
        uint32_t bit = sequence & (TCP_TX_BUFFER_BYTES - 1U);
        uint8_t mask = 1U << (bit & 7);
        if (value) bitmap[bit >> 3] |= mask;
        else bitmap[bit >> 3] &= (uint8_t)~mask;
        sequence++;
        length--;
    }
}

/* All fields are protected by tcp_lock. One original transmission is timed
 * per flight; a retransmission cancels its ambiguous sample (Karn's rule). */
static void tcp_rto_sample(tcp_socket_t *sock, uint64_t now)
{
    uint64_t elapsed = hpet_elapsed_ms(sock->rtt_sent_at, now);
    uint32_t sample = elapsed ?
        (elapsed > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : (uint32_t)elapsed) : 1;
    if (!sock->rtt_valid) {
        sock->srtt_ms = sample;
        sock->rttvar_ms = (sample + 1) / 2;
        sock->rtt_valid = 1;
    } else {
        uint32_t error = sock->srtt_ms > sample ?
            sock->srtt_ms - sample : sample - sock->srtt_ms;
        sock->rttvar_ms = (3 * sock->rttvar_ms + error + 2) / 4;
        sock->srtt_ms = (7 * sock->srtt_ms + sample + 4) / 8;
    }
    uint32_t variation = 4 * sock->rttvar_ms;
    uint32_t computed = sock->srtt_ms + (variation ? variation : 1);
    sock->rto_ms = computed < TCP_RTO_MIN_MS ? TCP_RTO_MIN_MS :
                   computed > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : computed;
    sock->rtt_pending = 0;
}

static void tcp_rto_backoff(tcp_socket_t *sock)
{
    sock->rtt_pending = 0;
    sock->recover_seq = sock->snd_nxt;
    sock->duplicate_acks = 0;
    sock->limited_transmit = 0;
    sock->fast_recovery = 0;
    sock->fast_retransmit_pending = 0;
    sock->fast_retransmit_forced = 0;
    sock->sack_recovery_active = 0;
    sock->sack_rescue_sent = 0;
    sock->sack_rescue_after = 0;
    /* A receiver may renege on a SACK. After an RTO, trust only cumulative
     * ACKs and rebuild the scoreboard from new SACK options. */
    if (sock->tx.sack_bitmap) {
        memset(sock->tx.sack_bitmap, 0, TCP_TX_BITMAP_BYTES);
        memset(sock->tx.retransmit_bitmap, 0, TCP_TX_BITMAP_BYTES);
        sock->tx.sack_highest = sock->snd_una;
    }
    uint32_t rto = sock->rto_ms ? sock->rto_ms : TCP_RTO_MIN_MS;
    sock->rto_ms = rto >= TCP_RTO_MAX_MS / 2 ?
                   TCP_RTO_MAX_MS : rto * 2;
    if (sock->sending && sock->remote_mss) {
        uint32_t flight = sock->snd_nxt - sock->snd_una;
        uint32_t minimum = 2U * sock->remote_mss;
        sock->ssthresh = flight / 2 > minimum ? flight / 2 : minimum;
        sock->cwnd = sock->remote_mss;
        sock->ca_acked = 0;
    }
}

static uint32_t tcp_initial_cwnd(uint16_t mss)
{
    uint32_t segments = mss > 2190 ? 2 : mss > 1095 ? 3 : 4;
    return segments * mss;
}

/* New cumulative ACKs grow cwnd; duplicate ACKs and pure window updates do
 * not. A sender may keep at most min(cwnd, advertised window) bytes in flight. */
static void tcp_cwnd_acked(tcp_socket_t *sock, uint32_t bytes)
{
    if (!sock->sending || !sock->remote_mss || !sock->cwnd || !bytes)
        return;
    if (sock->cwnd >= TCP_CWND_MAX) return;
    if (sock->cwnd < sock->ssthresh) {
        uint32_t increase = bytes < sock->remote_mss ? bytes :
                                                       sock->remote_mss;
        sock->cwnd += increase;
    } else {
        sock->ca_acked += bytes;
        if (sock->ca_acked >= sock->cwnd) {
            sock->ca_acked -= sock->cwnd;
            sock->cwnd += sock->remote_mss;
        }
    }
    if (sock->cwnd > TCP_CWND_MAX) sock->cwnd = TCP_CWND_MAX;
}

static int mac_equal(const uint8_t *a, const uint8_t *b)
{
    for (size_t i = 0; i < 6; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

/* All ARP cache helpers require state_lock. An unresolved entry also keeps
 * the last request time so concurrent callers do not flood one target. */
static arp_entry_t *arp_find(uint32_t ip, uint32_t generation)
{
    for (unsigned i = 0; i < ARP_CACHE_ENTRIES; i++)
        if (arp_cache[i].ip == ip &&
            arp_cache[i].ifindex == generation >> 24)
            return &arp_cache[i];
    return NULL;
}

static arp_entry_t *arp_slot(uint32_t ip, uint64_t now,
                             uint32_t generation)
{
    arp_entry_t *entry = arp_find(ip, generation);
    if (entry) return entry;
    entry = &arp_cache[0];
    for (unsigned i = 0; i < ARP_CACHE_ENTRIES; i++) {
        arp_entry_t *candidate = &arp_cache[i];
        if (!candidate->ip) { entry = candidate; break; }
        uint64_t used = candidate->valid ? candidate->learned_at :
                                               candidate->requested_at;
        uint64_t selected = entry->valid ? entry->learned_at :
                                            entry->requested_at;
        if (hpet_elapsed_ms(used, now) > hpet_elapsed_ms(selected, now))
            entry = candidate;
    }
    memset(entry, 0, sizeof(*entry));
    entry->ip = ip;
    entry->ifindex = generation >> 24;
    return entry;
}

static bool arp_lookup(uint32_t ip, uint8_t mac[6], uint64_t now,
                       uint32_t generation)
{
    arp_entry_t *entry = arp_find(ip, generation);
    if (!entry || !entry->valid) return false;
    if (hpet_elapsed_ms(entry->learned_at, now) >= ARP_CACHE_LIFETIME_MS) {
        entry->valid = 0;
        return false;
    }
    memcpy(mac, entry->mac, 6);
    return true;
}

static bool arp_request_due(uint32_t ip, uint64_t now,
                            uint32_t generation)
{
    arp_entry_t *entry = arp_slot(ip, now, generation);
    if (entry->requested &&
        hpet_elapsed_ms(entry->requested_at, now) < ARP_REQUEST_INTERVAL_MS)
        return false;
    entry->requested = 1;
    entry->requested_at = now;
    return true;
}

static void arp_learn(uint32_t ip, const uint8_t mac[6], uint64_t now,
                      uint32_t generation)
{
    arp_entry_t *entry = arp_slot(ip, now, generation);
    memcpy(entry->mac, mac, 6);
    entry->learned_at = now;
    entry->valid = 1;
    entry->requested = 0;
}

static int unicast_ip(uint32_t ip)
{
    uint8_t first = ip >> 24;
    return first && first != 127 && first < 224;
}

static net_ipv4_config_t config_snapshot(uint32_t *generation)
{
    spin_lock(&state_lock);
    if (primary_config.address && primary_config.lease_seconds &&
        primary_config.lease_seconds != UINT32_MAX &&
        hpet_elapsed_ms(primary_lease_started, hpet_counter_now()) >=
            (uint64_t)primary_config.lease_seconds * 1000) {
        /* A one-shot DHCP client must not keep an expired address alive. */
        uint32_t old_generation = config_generation;
        primary_config = (net_ipv4_config_t){0};
        config_generation++;
        for (unsigned i = 0; i < ARP_CACHE_ENTRIES; i++)
            if (arp_cache[i].ifindex == 1)
                memset(&arp_cache[i], 0, sizeof(arp_cache[i]));
        for (unsigned i = 0; i < REDIRECT_ROUTES; i++)
            if (redirect_routes[i].generation == old_generation)
                redirect_routes[i].destination = 0;
    }
    net_ipv4_config_t config = primary_config;
    if (generation) *generation = config_generation;
    spin_unlock(&state_lock);
    return config;
}

static net_if_state_t *iface_from_generation(uint32_t generation)
{
    unsigned index = generation >> 24;
    if (!index || index > device_count) return NULL;
    net_if_state_t *iface = &ifaces[index - 1];
    return iface->device && iface->generation == generation ? iface : NULL;
}

static bool generation_valid(uint32_t generation)
{
    spin_lock(&state_lock);
    bool valid = iface_from_generation(generation) != NULL;
    spin_unlock(&state_lock);
    return valid;
}

static int fragment_generation_valid(uint32_t generation)
{
    return generation_valid(generation);
}

static net_device_t *device_from_generation(uint32_t generation)
{
    unsigned index = generation >> 24;
    return index && index <= device_count ? ifaces[index - 1].device : NULL;
}

/* An address on an interface is a local identity, not necessarily its
 * preferred source. Receive replies must use the address the peer targeted. */
static net_ipv4_config_t config_snapshot_if(uint32_t ifindex,
                                             uint32_t local_address,
                                             uint32_t *generation)
{
    net_ipv4_config_t config = {0};
    spin_lock(&state_lock);
    if (ifindex && ifindex <= device_count) {
        net_if_state_t *iface = &ifaces[ifindex - 1];
        config = iface->primary;
        for (unsigned i = 0; i < iface->alias_count; i++) {
            if (iface->aliases[i].address != local_address &&
                !(~iface->aliases[i].netmask > 1U &&
                  (iface->aliases[i].address |
                   ~iface->aliases[i].netmask) == local_address)) continue;
            config.address = iface->aliases[i].address;
            config.netmask = iface->aliases[i].netmask;
            config.gateway = 0;
            config.lease_seconds = iface->aliases[i].lease_seconds;
            break;
        }
        if (generation) *generation = iface->generation;
    } else if (generation) *generation = 0;
    spin_unlock(&state_lock);
    return config;
}

static bool address_owned(uint32_t ifindex, uint32_t address)
{
    bool owned = false;
    spin_lock(&state_lock);
    if (ifindex && ifindex <= device_count) {
        net_if_state_t *iface = &ifaces[ifindex - 1];
        owned = iface->primary.address == address;
        for (unsigned i = 0; i < iface->alias_count && !owned; i++)
            owned = iface->aliases[i].address == address;
    }
    spin_unlock(&state_lock);
    return owned;
}

typedef struct route_choice {
    net_ipv4_config_t source;
    net_device_t *device;
    net_route_result_t route;
    uint32_t generation;
    unsigned prefix_bits;
    bool found;
} route_choice_t;

static unsigned prefix_bits(uint32_t mask)
{
    unsigned bits = 0;
    while (mask) { bits += mask & 1U; mask >>= 1; }
    return bits;
}

/* Called under state_lock. A more specific route wins; metric and stable
 * PCI enumeration order break ties. Explicit source binding restricts the
 * search to the interface that owns that address. */
static void consider_route(route_choice_t *best, net_if_state_t *iface,
                           uint32_t source, uint32_t mask,
                           uint32_t network, uint32_t route_mask,
                           uint32_t gateway, uint32_t metric,
                           uint32_t destination, uint32_t required_source)
{
    if (!source || destination == source ||
        (required_source && source != required_source) ||
        (destination & route_mask) != network || !iface->link_state)
        return;
    if (!gateway && route_mask == mask &&
        network == (source & mask) && ~mask > 1U &&
        ((destination & ~mask) == 0 ||
         (destination & ~mask) == ~mask)) return;
    unsigned bits = prefix_bits(route_mask);
    if (best->found && (bits < best->prefix_bits ||
        (bits == best->prefix_bits &&
         (metric > best->route.metric ||
          (metric == best->route.metric &&
           iface->device->ifindex >= best->route.ifindex)))))
        return;
    best->found = true;
    best->prefix_bits = bits;
    best->device = iface->device;
    best->generation = iface->generation;
    best->source = (net_ipv4_config_t){
        .address = source, .netmask = mask, .gateway = gateway,
        .dns = iface->primary.dns
    };
    best->route = (net_route_result_t){
        .ifindex = iface->device->ifindex, .source = source,
        .next_hop = gateway ? gateway : destination,
        .gateway = gateway,
        .network = network, .netmask = route_mask, .metric = metric
    };
}

static int route_lookup(uint32_t destination, uint32_t required_source,
                        uint32_t required_ifindex, route_choice_t *result)
{
    if (!unicast_ip(destination) || !result) return -1;
    route_choice_t best = {0};
    spin_lock(&state_lock);
    for (unsigned n = 0; n < device_count; n++) {
        net_if_state_t *iface = &ifaces[n];
        if (required_ifindex && required_ifindex != n + 1) continue;
        net_if_address_t addresses[NET_ADDRESSES_PER_INTERFACE] = {
            {.address = iface->primary.address,
             .netmask = iface->primary.netmask}
        };
        for (unsigned i = 0; i < iface->alias_count; i++)
            addresses[i + 1] = iface->aliases[i];
        unsigned count = iface->primary.address ? iface->alias_count + 1 : 0;
        for (unsigned i = 0; i < count; i++) {
            net_if_address_t *addr = &addresses[i];
            consider_route(&best, iface, addr->address, addr->netmask,
                           addr->address & addr->netmask, addr->netmask,
                           0, 0, destination, required_source);
        }
        for (unsigned r = 0; r < iface->route_count; r++) {
            net_if_route_t *route = &iface->routes[r];
            for (unsigned i = 0; i < count; i++) {
                net_if_address_t *addr = &addresses[i];
                if (route->gateway &&
                    (route->gateway & addr->netmask) !=
                    (addr->address & addr->netmask)) continue;
                consider_route(&best, iface, addr->address, addr->netmask,
                               route->network, route->netmask,
                               route->gateway, route->metric,
                               destination, required_source);
            }
        }
        if (iface->primary.gateway)
            consider_route(&best, iface, iface->primary.address,
                           iface->primary.netmask, 0, 0,
                           iface->primary.gateway, 100 + n,
                           destination, required_source);
    }
    spin_unlock(&state_lock);
    if (!best.found) return -1;
    *result = best;
    return 0;
}

static int on_link(const net_ipv4_config_t *config, uint32_t ip)
{
    if (!config->address || !config->netmask || !unicast_ip(ip) ||
        ip == config->address ||
        (ip & config->netmask) != (config->address & config->netmask))
        return 0;
    uint32_t hosts = ~config->netmask;
    return hosts <= 1 || ((ip & hosts) != 0 && (ip & hosts) != hosts);
}

static bool local_broadcast(const net_ipv4_config_t *config,
                            uint32_t destination)
{
    if (destination == 0xffffffffU) return true;
    if (!config->address || !config->netmask || ~config->netmask <= 1U)
        return false;
    return destination == (config->address | ~config->netmask);
}

/* Requires state_lock. Expired entries fall back to the configured gateway. */
static redirect_route_t *redirect_find(uint32_t destination,
                                       uint32_t generation, uint64_t now)
{
    for (unsigned i = 0; i < REDIRECT_ROUTES; i++) {
        redirect_route_t *route = &redirect_routes[i];
        if (route->destination != destination ||
            route->generation != generation) continue;
        if (hpet_elapsed_ms(route->learned_at, now) >=
            REDIRECT_LIFETIME_MS) {
            route->destination = 0;
            return NULL;
        }
        return route;
    }
    return NULL;
}

static int next_hop(const net_ipv4_config_t *config, uint32_t generation,
                    uint32_t destination, uint32_t *hop)
{
    route_choice_t choice;
    if (!config->address || destination == config->address ||
        route_lookup(destination, config->address, generation >> 24,
                     &choice) ||
        choice.generation != generation)
        return -1;
    *hop = choice.route.next_hop;
    if (choice.route.gateway) {
        spin_lock(&state_lock);
        if (iface_from_generation(generation)) {
            redirect_route_t *route = redirect_find(destination, generation,
                                                    hpet_counter_now());
            if (route) *hop = route->gateway;
        }
        spin_unlock(&state_lock);
    }
    return 0;
}

static int valid_config(uint32_t ip, uint32_t mask, uint32_t gateway)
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
    return 0;
}

int net_if_get(uint32_t ifindex, net_if_info_t *user_info)
{
    if (!ifindex || ifindex > device_count) return OS_ERR_NOT_FOUND;
    if (!user_buffer_accessible(get_current()->cr3, user_info,
                                sizeof(*user_info), true))
        return OS_ERR_BAD_ADDRESS;
    net_if_info_t info = {0};
    net_if_state_t *iface = &ifaces[ifindex - 1];
    spin_lock(&state_lock);
    info.ifindex = ifindex;
    memcpy(info.mac, iface->device->mac, sizeof(info.mac));
    info.link_up = iface->link_state;
    if (iface->primary.address) {
        info.config.addresses[0] = (net_if_address_t){
            .address = iface->primary.address,
            .netmask = iface->primary.netmask,
            .lease_seconds = iface->primary.lease_seconds
        };
        info.config.address_count = iface->alias_count + 1;
        for (unsigned i = 0; i < iface->alias_count; i++)
            info.config.addresses[i + 1] = iface->aliases[i];
    }
    info.config.route_count = iface->route_count;
    for (unsigned i = 0; i < iface->route_count; i++)
        info.config.routes[i] = iface->routes[i];
    if (iface->primary.gateway &&
        info.config.route_count < NET_IF_ROUTE_CAP)
        info.config.routes[info.config.route_count++] = (net_if_route_t){
            .gateway = iface->primary.gateway, .metric = 100 + ifindex - 1
        };
    info.config.dns = iface->primary.dns;
    spin_unlock(&state_lock);
    return copy_to_user(user_info, &info, sizeof(info));
}

int net_if_replace(uint32_t ifindex, const net_if_config_t *user_config)
{
    if (!ifindex || ifindex > device_count) return OS_ERR_NOT_FOUND;
    if (!user_buffer_accessible(get_current()->cr3, user_config,
                                sizeof(*user_config), false))
        return OS_ERR_BAD_ADDRESS;
    net_if_config_t config = *user_config;
    if (config.address_count > NET_ADDRESSES_PER_INTERFACE ||
        config.route_count > NET_ROUTES_PER_INTERFACE ||
        (!config.address_count && (config.route_count || config.dns)) ||
        (config.dns && !unicast_ip(config.dns)))
        return OS_ERR_INVALID;
    for (unsigned i = 0; i < config.address_count; i++) {
        net_if_address_t *addr = &config.addresses[i];
        if (!addr->address || valid_config(addr->address, addr->netmask, 0))
            return OS_ERR_INVALID;
        for (unsigned j = 0; j < i; j++)
            if (config.addresses[j].address == addr->address)
                return OS_ERR_ADDR_IN_USE;
    }
    for (unsigned i = 0; i < config.route_count; i++) {
        net_if_route_t *route = &config.routes[i];
        uint32_t inv = ~route->netmask;
        if ((inv & (inv + 1U)) ||
            (route->network & inv) ||
            (route->gateway && !unicast_ip(route->gateway)))
            return OS_ERR_INVALID;
        if (route->gateway) {
            bool reachable = false;
            for (unsigned j = 0; j < config.address_count; j++) {
                net_if_address_t *addr = &config.addresses[j];
                if ((route->gateway & addr->netmask) ==
                    (addr->address & addr->netmask) &&
                    route->gateway != addr->address)
                    reachable = true;
            }
            if (!reachable) return OS_ERR_NET_UNREACH;
        }
    }
    spin_lock(&state_lock);
    for (unsigned n = 0; n < device_count; n++) {
        if (n + 1 == ifindex) continue;
        net_if_state_t *other = &ifaces[n];
        for (unsigned i = 0; i < config.address_count; i++) {
            uint32_t address = config.addresses[i].address;
            if (other->primary.address == address) {
                spin_unlock(&state_lock);
                return OS_ERR_ADDR_IN_USE;
            }
            for (unsigned j = 0; j < other->alias_count; j++)
                if (other->aliases[j].address == address) {
                    spin_unlock(&state_lock);
                    return OS_ERR_ADDR_IN_USE;
                }
        }
    }
    net_if_state_t *iface = &ifaces[ifindex - 1];
    bool changed = iface->primary.address !=
                   (config.address_count ? config.addresses[0].address : 0) ||
                   iface->primary.netmask !=
                   (config.address_count ? config.addresses[0].netmask : 0) ||
                   iface->alias_count >
                   (config.address_count ? config.address_count - 1 : 0);
    if (!changed) {
        for (unsigned i = 1; i <= iface->alias_count; i++)
            if (iface->aliases[i - 1].address != config.addresses[i].address ||
                iface->aliases[i - 1].netmask != config.addresses[i].netmask)
                changed = true;
    }
    bool routes_changed = iface->primary.gateway != 0 ||
                          iface->route_count != config.route_count;
    if (!routes_changed)
        for (unsigned i = 0; i < config.route_count; i++)
            if (memcmp(&iface->routes[i], &config.routes[i],
                       sizeof(net_if_route_t))) routes_changed = true;
    uint32_t old_generation = iface->generation;
    iface->primary = (net_ipv4_config_t){.dns = config.dns};
    if (config.address_count) {
        iface->primary.address = config.addresses[0].address;
        iface->primary.netmask = config.addresses[0].netmask;
        iface->primary.lease_seconds = config.addresses[0].lease_seconds;
    }
    iface->lease_started = hpet_counter_now();
    iface->alias_count = config.address_count ? config.address_count - 1 : 0;
    for (unsigned i = 0; i < iface->alias_count; i++)
        iface->aliases[i] = config.addresses[i + 1];
    iface->route_count = config.route_count;
    for (unsigned i = 0; i < iface->route_count; i++)
        iface->routes[i] = config.routes[i];
    if (changed) {
        iface->generation = (ifindex << 24) |
            ((iface->generation + 1U) & 0x00ffffffU);
        if (!(iface->generation & 0x00ffffffU)) iface->generation++;
        for (unsigned i = 0; i < ARP_CACHE_ENTRIES; i++)
            if (arp_cache[i].ifindex == ifindex)
                memset(&arp_cache[i], 0, sizeof(arp_cache[i]));
    }
    if (changed || routes_changed)
        for (unsigned i = 0; i < REDIRECT_ROUTES; i++)
            if (redirect_routes[i].generation == old_generation)
                redirect_routes[i].destination = 0;
    spin_unlock(&state_lock);
    if ((changed || routes_changed) && net_event_ready)
        irq_event_signal(&net_event);
    return 0;
}

int net_route_query(uint32_t destination, uint32_t local_address,
                    net_route_result_t *user_result)
{
    if (!user_buffer_accessible(get_current()->cr3, user_result,
                                sizeof(*user_result), true))
        return OS_ERR_BAD_ADDRESS;
    route_choice_t choice;
    if (route_lookup(destination, local_address, 0, &choice))
        return OS_ERR_NET_UNREACH;
    return copy_to_user(user_result, &choice.route, sizeof(choice.route));
}

int net_configure(uint32_t ip, uint32_t mask, uint32_t gateway)
{
    if (valid_config(ip, mask, gateway)) return -1;
    spin_lock_init(&state_lock);
    spin_lock_init(&udp_lock);
    spin_lock_init(&tcp_lock);
    spin_lock_init(&control_lock);
    config_generation = 0x01000001U;
    ifaces[0].previous_link = -1;
    primary_config = (net_ipv4_config_t){
        .address = ip, .netmask = mask, .gateway = gateway
    };
    return 0;
}

int net_is_configured(void)
{
    return config_snapshot(NULL).address != 0;
}

int net_get_info(net_interface_info_t *user_info)
{
    if (!active_device) return OS_ERR_UNAVAILABLE;
    if (!user_buffer_accessible(get_current()->cr3, user_info,
                                sizeof(*user_info), true))
        return OS_ERR_BAD_ADDRESS;
    net_interface_info_t info = {0};
    uint32_t generation;
    for (;;) {
        info.ipv4 = config_snapshot(&generation);
        spin_lock(&state_lock);
        if (generation == config_generation) {
            if (info.ipv4.lease_seconds == UINT32_MAX) {
                info.lease_remaining_seconds = UINT32_MAX;
            } else if (info.ipv4.lease_seconds) {
                uint64_t elapsed = hpet_elapsed_ms(primary_lease_started,
                                                   hpet_counter_now());
                uint64_t lifetime = (uint64_t)info.ipv4.lease_seconds * 1000;
                if (elapsed < lifetime)
                    info.lease_remaining_seconds =
                        (uint32_t)((lifetime - elapsed + 999) / 1000);
            }
            spin_unlock(&state_lock);
            break;
        }
        spin_unlock(&state_lock);
    }
    memcpy(info.mac, active_device->mac, sizeof(info.mac));
    info.link_up = active_device->link_up(active_device->context) != 0;
    return copy_to_user(user_info, &info, sizeof(info));
}

int net_set_config(const net_ipv4_config_t *user_config)
{
    if (!active_device) return OS_ERR_UNAVAILABLE;
    /* This legacy ABI describes exactly one NIC. Multi-NIC policy must use
     * net_if_replace so it cannot erase another interface's socket state. */
    if (device_count != 1) return OS_ERR_INVALID;
    if (!user_buffer_accessible(get_current()->cr3, user_config,
                                sizeof(*user_config), false))
        return OS_ERR_BAD_ADDRESS;
    net_ipv4_config_t config = *user_config;
    if ((config.lease_seconds && !config.address) ||
        (config.dns && (!config.address || !unicast_ip(config.dns))) ||
        valid_config(config.address, config.netmask, config.gateway))
        return OS_ERR_INVALID;
    spin_lock(&state_lock);
    bool route_changed = primary_config.address != config.address ||
                         primary_config.netmask != config.netmask ||
                         primary_config.gateway != config.gateway;
    primary_config = config;
    primary_lease_started = hpet_counter_now();
    /* A renewed lease or DNS change does not alter existing TCP tuples.
     * Invalidate them only when the address or route actually moves. */
    if (route_changed) config_generation++;
    if (route_changed) {
        memset(arp_cache, 0, sizeof(arp_cache));
        memset(redirect_routes, 0, sizeof(redirect_routes));
    }
    spin_unlock(&state_lock);
    if (route_changed) {
        /* A queued datagram for the old address cannot be delivered after
         * moving routes. A lease extension keeps the socket queues intact. */
        udp_datagram_t *discarded[UDP_SOCKETS_MAX * UDP_QUEUE_DEPTH];
        unsigned discarded_count = 0;
        spin_lock(&udp_lock);
        for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++) {
            if (udp_sockets[i]) {
                udp_socket_t *sock = udp_sockets[i];
                for (unsigned j = 0; j < sock->count; j++) {
                    unsigned slot = (sock->head + j) % UDP_QUEUE_DEPTH;
                    discarded[discarded_count++] = sock->queue[slot];
                    sock->queue[slot] = NULL;
                }
                sock->head = sock->count = 0;
                sock->sent_next = 0;
                memset(sock->sent, 0, sizeof(sock->sent));
                sock->error_head = sock->error_count = 0;
                sock->error_valid = 0;
            }
        }
        spin_unlock(&udp_lock);
        /* Broadcast fanout can put the same datagram in several queues.
         * Each removed queue entry releases only its own reference; a
         * concurrent reader may still own another reference. */
        for (unsigned i = 0; i < discarded_count; i++)
            if (atomic_dec_and_test(&discarded[i]->refs))
                kfree(discarded[i]);
    }
    return 0;
}

int net_register_device(net_device_t *device)
{
    if (!device || !device->send || !device->poll ||
        !device->link_up || device_count == NET_INTERFACES_MAX)
        return -1;
    if (!active_device) {
        if (irq_event_init(&net_event))
            return -1;
        net_event_ready = 1;
        if (!irq_event_init(&tcp_event))
            tcp_event_ready = 1;
        if (!irq_event_init(&udp_event))
            udp_event_ready = 1;
        active_device = device;
    }
    device->ifindex = ++device_count;
    net_if_state_t *iface = &ifaces[device->ifindex - 1];
    iface->device = device;
    iface->generation = device->ifindex << 24 | 1U;
    iface->previous_link = -1;
    iface->link_state = device->link_up(device->context) != 0;
    device->next = NULL;
    if (!devices) devices = device;
    else {
        net_device_t *tail = devices;
        while (tail->next) tail = tail->next;
        tail->next = device;
    }
    net_ipv4_config_t config =
        config_snapshot_if(device->ifindex, 0, NULL);
    wb_printf("[  NET  ] IPv4 %d.%d.%d.%d mask %d.%d.%d.%d gateway %d.%d.%d.%d MAC %x:%x:%x:%x:%x:%x\n",
              config.address >> 24, (config.address >> 16) & 255,
              (config.address >> 8) & 255, config.address & 255,
              config.netmask >> 24, (config.netmask >> 16) & 255,
              (config.netmask >> 8) & 255, config.netmask & 255,
              config.gateway >> 24, (config.gateway >> 16) & 255,
              (config.gateway >> 8) & 255, config.gateway & 255,
              device->mac[0], device->mac[1], device->mac[2],
              device->mac[3], device->mac[4], device->mac[5]);
    return 0;
}

static void ethernet_header(uint8_t *frame, const uint8_t *destination,
                            uint16_t type, uint32_t generation)
{
    net_device_t *device = device_from_generation(generation);
    memcpy(frame, destination, 6);
    if (device) memcpy(frame + 6, device->mac, 6);
    put16(frame + 12, type);
}

static int send_arp(uint16_t operation, const uint8_t *destination,
                    uint32_t target_ip, const uint8_t *target_mac,
                    const net_ipv4_config_t *config, uint32_t generation,
                    bool queued);

/* The socket's MAC is a fallback while an updated route is unresolved.
 * Recheck ARP at transmit time so route changes also affect control frames
 * built earlier under tcp_lock. The RX worker must never wait for ARP. */
static bool refresh_frame_route(uint8_t *frame, size_t length,
                                uint32_t generation)
{
    if (length < 14 + 20 || be16(frame + 12) != ETH_IPV4 ||
        (frame[0] & 1))
        return true;
    const uint8_t *ip = frame + 14;
    if ((ip[0] >> 4) != 4 || (ip[0] & 15U) < 5 ||
        length < 14U + (size_t)(ip[0] & 15U) * 4U)
        return false;
    net_ipv4_config_t config =
        config_snapshot_if(generation >> 24, be32(ip + 12), NULL);
    if (!config.address || be32(ip + 12) != config.address) return false;
    uint32_t hop;
    if (next_hop(&config, generation, be32(ip + 16), &hop)) return false;
    uint8_t mac[6];
    uint64_t now = hpet_counter_now();
    spin_lock(&state_lock);
    bool found = iface_from_generation(generation) &&
                 arp_lookup(hop, mac, now, generation);
    bool request = !found && iface_from_generation(generation) &&
                   arp_request_due(hop, now, generation);
    spin_unlock(&state_lock);
    if (found) {
        memcpy(frame, mac, sizeof(mac));
    } else if (request) {
        static const uint8_t broadcast[6] = {255,255,255,255,255,255};
        send_arp(1, broadcast, hop, NULL, &config, generation, true);
    }
    return true;
}

/* Control frames are generated from both the RX worker and user syscalls.
 * Keep a bounded copy until the NIC accepts it; the worker is the sole
 * consumer, so temporary TX-ring contention does not lose an ACK or RST. */
static int send_control_frame(const uint8_t *frame, size_t length,
                              uint32_t generation)
{
    uint32_t ifindex = generation >> 24;
    if (!net_event_ready || !ifindex || ifindex > device_count ||
        length > NET_ETH_FRAME_MAX) return -1;
    spin_lock(&control_lock);
    net_control_ring_t *queue = &control_queues[ifindex - 1];
    if (queue->count == NET_CONTROL_QUEUE_DEPTH) {
        spin_unlock(&control_lock);
        return -1;
    }
    net_control_frame_t *item = &queue->frames[
        (queue->head + queue->count) % NET_CONTROL_QUEUE_DEPTH];
    memcpy(item->bytes, frame, length);
    item->length = length;
    item->generation = generation;
    item->queued_at = hpet_counter_now();
    queue->count++;
    spin_unlock(&control_lock);
    irq_event_signal(&net_event);
    return 0;
}

static void drain_control_frames(void)
{
    for (unsigned ifindex = 1; ifindex <= device_count; ifindex++) {
        net_control_ring_t *queue = &control_queues[ifindex - 1];
        for (unsigned done = 0; done < NET_CONTROL_QUEUE_DEPTH; done++) {
            uint8_t frame[NET_ETH_FRAME_MAX];
            size_t length;
            uint32_t generation;
            uint64_t queued_at;
            spin_lock(&control_lock);
            if (!queue->count) {
                spin_unlock(&control_lock);
                break;
            }
            net_control_frame_t *item = &queue->frames[queue->head];
            length = item->length;
            generation = item->generation;
            queued_at = item->queued_at;
            memcpy(frame, item->bytes, length);
            spin_unlock(&control_lock);

            net_device_t *device = device_from_generation(generation);
            bool stale = !device || !generation_valid(generation) ||
                !device->link_up(device->context) ||
                hpet_elapsed_ms(queued_at, hpet_counter_now()) >=
                    NET_CONTROL_QUEUE_LIFETIME_MS;
            if (!stale && !refresh_frame_route(frame, length, generation))
                stale = true;
            if (!stale && !firewall_allow_egress(device->ifindex, frame, length))
                stale = true;
            if (!stale && device->send(device->context, frame, length))
                break;
            spin_lock(&control_lock);
            queue->head = (queue->head + 1) % NET_CONTROL_QUEUE_DEPTH;
            queue->count--;
            spin_unlock(&control_lock);
        }
    }
}

/* The driver returns failure without taking ownership of the frame when
 * another sender holds the TX lock or all descriptors are in flight. Give a
 * task a short chance to retry instead of reporting a transient busy ring
 * as a network failure. Never use this from the RX thread or a hard IRQ. */
static int send_data_frame(uint8_t *frame, size_t length,
                           uint32_t generation)
{
    uint64_t started = hpet_counter_now();
    for (;;) {
        net_device_t *device = device_from_generation(generation);
        if (!device || !generation_valid(generation) ||
            !device->link_up(device->context))
            return OS_ERR_UNAVAILABLE;
        if (!refresh_frame_route(frame, length, generation))
            return OS_ERR_NET_UNREACH;
        if (!firewall_allow_egress(device->ifindex, frame, length))
            return OS_ERR_NOT_PERMITTED;
        if (!device->send(device->context, frame, length))
            return 0;
        if (hpet_elapsed_ms(started, hpet_counter_now()) >= 20)
            return OS_ERR_AGAIN;
        sys_yield();
    }
}

static int send_arp(uint16_t operation, const uint8_t *destination,
                    uint32_t target_ip, const uint8_t *target_mac,
                    const net_ipv4_config_t *config, uint32_t generation,
                    bool queued)
{
    uint8_t frame[60] = {0};
    ethernet_header(frame, destination, ETH_ARP, generation);
    uint8_t *arp = frame + 14;
    put16(arp, 1);
    put16(arp + 2, ETH_IPV4);
    arp[4] = 6;
    arp[5] = 4;
    put16(arp + 6, operation);
    net_device_t *device = device_from_generation(generation);
    if (!device) return OS_ERR_UNAVAILABLE;
    memcpy(arp + 8, device->mac, 6);
    put32(arp + 14, config->address);
    if (target_mac)
        memcpy(arp + 18, target_mac, 6);
    put32(arp + 24, target_ip);
    if (queued || operation == 2)
        return send_control_frame(frame, sizeof(frame), generation);
    return send_data_frame(frame, sizeof(frame), generation);
}

/* R1 negative advice: a failed redirected gateway falls back to the
 * configured gateway. Otherwise revalidate the current next-hop MAC.
 * Keep the old Ethernet MAC in already-built TCP frames until ARP replies. */
static void route_negative_advice(uint32_t destination,
                                  uint32_t local_address,
                                  uint32_t generation)
{
    route_choice_t base;
    if (route_lookup(destination, local_address, generation >> 24, &base) ||
        base.generation != generation) return;
    net_ipv4_config_t config = base.source;
    uint32_t hop = base.route.next_hop;
    spin_lock(&state_lock);
    if (!iface_from_generation(generation)) {
        spin_unlock(&state_lock);
        return;
    }
    redirect_route_t *redirect = redirect_find(destination, generation,
                                               hpet_counter_now());
    if (redirect) {
        redirect->destination = 0;
    }
    arp_entry_t *entry = arp_find(hop, generation);
    if (entry) {
        entry->valid = 0;
        entry->requested = 0;
    }
    bool request = arp_request_due(hop, hpet_counter_now(), generation);
    spin_unlock(&state_lock);
    if (request) {
        static const uint8_t broadcast[6] = {255,255,255,255,255,255};
        send_arp(1, broadcast, hop, NULL, &config, generation, true);
    }
}

static void receive_arp(net_device_t *device, const uint8_t *frame,
                        size_t length)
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
    static const uint8_t zero_mac[6] = {0};
    if ((operation != 1 && operation != 2) ||
        !mac_equal(arp + 8, frame + 6) || (arp[8] & 1) ||
        mac_equal(arp + 8, zero_mac) ||
        (operation == 2 && !mac_equal(arp + 18, device->mac)))
        return;
    if (!mac_equal(arp + 8, device->mac)) {
        spin_lock(&state_lock);
        if (probe.active && probe.ifindex == device->ifindex &&
            (sender == probe.address ||
             (operation == 1 && sender == 0 && target == probe.address)))
            probe.conflict = 1;
        spin_unlock(&state_lock);
    }
    uint32_t generation;
    net_ipv4_config_t config =
        config_snapshot_if(device->ifindex, target, &generation);
    if (!on_link(&config, sender))
        return;
    spin_lock(&state_lock);
    /* A peer's announcement can update an existing mapping even when its
     * ARP target is itself. Do not populate new entries from unrelated
     * unsolicited traffic. */
    if (iface_from_generation(generation) &&
        (target == config.address || arp_find(sender, generation))) {
        arp_learn(sender, arp + 8, hpet_counter_now(), generation);
    }
    spin_unlock(&state_lock);
    if (operation == 1 && target == config.address &&
        generation_valid(generation))
        send_arp(2, arp + 8, sender, arp + 8, &config, generation, true);
}

static int wait_probe(uint32_t wait_ms, uint32_t generation)
{
    uint64_t started = hpet_counter_now();
    for (;;) {
        spin_lock(&state_lock);
        bool conflict = probe.conflict;
        bool changed = !iface_from_generation(generation);
        spin_unlock(&state_lock);
        if (conflict) return 1;
        if (changed) return OS_ERR_AGAIN;
        net_device_t *device = device_from_generation(generation);
        if (!device || !device->link_up(device->context))
            return OS_ERR_NET_UNREACH;
        if (hpet_elapsed_ms(started, hpet_counter_now()) >= wait_ms)
            return 0;
        sys_yield();
    }
}

int net_probe_address_if(uint32_t ifindex, uint32_t address,
                          uint32_t netmask)
{
    if (!address || valid_config(address, netmask, 0))
        return OS_ERR_INVALID;
    if (!ifindex || ifindex > device_count)
        return OS_ERR_UNAVAILABLE;
    net_device_t *device = ifaces[ifindex - 1].device;
    if (!device || !device->link_up(device->context))
        return OS_ERR_NET_UNREACH;
    uint32_t generation;
    (void)config_snapshot_if(ifindex, 0, &generation);
    spin_lock(&state_lock);
    if (probe.active || !iface_from_generation(generation)) {
        spin_unlock(&state_lock);
        return NET_PROBE_BUSY;
    }
    probe.active = 1;
    probe.conflict = 0;
    probe.address = address;
    probe.ifindex = ifindex;
    spin_unlock(&state_lock);

    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    const net_ipv4_config_t zero = {0};
    int result = wait_probe(hpet_counter_now() % 1000, generation);
    for (unsigned n = 0; n < 3 && result == 0; n++) {
        int sent = send_arp(1, broadcast, address, NULL, &zero, generation,
                            false);
        if (sent < 0) {
            result = sent;
            break;
        }
        unsigned wait_ms = n == 2 ? 2000 :
                           1000 + hpet_counter_now() % 1000;
        result = wait_probe(wait_ms, generation);
    }
    spin_lock(&state_lock);
    if (probe.conflict) result = NET_PROBE_CONFLICT;
    probe.active = 0;
    spin_unlock(&state_lock);
    return result;
}

int net_probe_address(uint32_t address, uint32_t netmask)
{
    return net_probe_address_if(1, address, netmask);
}

/* Called with udp_lock held. A unicast flow stays on one socket in a reuse
 * group; queue overflow drops that datagram instead of moving the flow. */
static bool udp_matches(const udp_socket_t *sock, uint16_t port,
                        uint32_t ifindex, uint32_t destination)
{
    return sock && sock->port == port &&
           (!sock->bound_ifindex || sock->bound_ifindex == ifindex) &&
           (!sock->bound_address || sock->bound_address == destination);
}

static udp_socket_t *udp_unicast_socket(uint16_t port, uint32_t hash,
                                        uint32_t ifindex,
                                        uint32_t destination)
{
    unsigned count = 0;
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (udp_matches(udp_sockets[i], port, ifindex, destination)) count++;
    if (!count) return NULL;
    unsigned selected = hash % count;
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (udp_matches(udp_sockets[i], port, ifindex, destination) &&
            !selected--) return udp_sockets[i];
    return NULL;
}

/* A full queue is still a bound port and must not cause Port Unreachable. */
typedef enum udp_delivery_result {
    UDP_DELIVERY_INVALID = -1,
    UDP_DELIVERY_HANDLED = 0,
    UDP_DELIVERY_UNBOUND = 1,
} udp_delivery_result_t;

static udp_delivery_result_t receive_udp(const uint8_t *ip,
                                         size_t header_bytes, size_t total,
                                         bool broadcast, uint32_t ifindex,
                                         uint32_t generation)
{
    const uint8_t *udp = ip + header_bytes;
    size_t available = total - header_bytes;
    if (available < 8) return UDP_DELIVERY_INVALID;
    size_t length = be16(udp + 4);
    if (length < 8 || length > available || length - 8 > UDP_RECV_MAX)
        return UDP_DELIVERY_INVALID;
    uint32_t source_ip = be32(ip + 12);
    if (be16(udp + 6) &&
        udp_checksum(source_ip, be32(ip + 16), udp, length))
        return UDP_DELIVERY_INVALID;

    uint16_t port = be16(udp + 2);
    uint32_t hash = source_ip ^ be32(ip + 16) ^
                    ((uint32_t)be16(udp) << 16) ^ port;
    hash ^= hash >> 16;
    hash *= 0x7feb352dU;
    hash ^= hash >> 15;
    bool listening = false, space = false;
    spin_lock(&udp_lock);
    if (broadcast) {
        for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++) {
            udp_socket_t *sock = udp_sockets[i];
            if (!udp_matches(sock, port, ifindex, be32(ip + 16))) continue;
            listening = true;
            if (sock->count < UDP_QUEUE_DEPTH) space = true;
        }
    } else {
        udp_socket_t *sock = udp_unicast_socket(port, hash, ifindex,
                                                be32(ip + 16));
        listening = sock != NULL;
        space = sock && sock->count < UDP_QUEUE_DEPTH;
    }
    spin_unlock(&udp_lock);
    if (!listening) return UDP_DELIVERY_UNBOUND;
    if (!space) return UDP_DELIVERY_HANDLED;

    udp_datagram_t *packet = kmalloc(sizeof(*packet) + length - 8);
    if (!packet) return UDP_DELIVERY_HANDLED;
    packet->source.ip = source_ip;
    packet->source.port = be16(udp);
    packet->source.reserved = 0;
    packet->generation = generation;
    packet->length = length - 8;
    memcpy(packet->data, udp + 8, packet->length);
    atomic_set(&packet->refs, 0);
    bool queued = false;
    spin_lock(&udp_lock);
    if (broadcast) {
        for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++) {
            udp_socket_t *sock = udp_sockets[i];
            if (!udp_matches(sock, port, ifindex, be32(ip + 16)) ||
                sock->count == UDP_QUEUE_DEPTH) continue;
            atomic_inc(&packet->refs);
            sock->queue[(sock->head + sock->count) % UDP_QUEUE_DEPTH] = packet;
            sock->count++;
            queued = true;
        }
    } else {
        udp_socket_t *sock = udp_unicast_socket(port, hash, ifindex,
                                                be32(ip + 16));
        if (sock && sock->count < UDP_QUEUE_DEPTH) {
            atomic_inc(&packet->refs);
            sock->queue[(sock->head + sock->count) % UDP_QUEUE_DEPTH] = packet;
            sock->count++;
            queued = true;
        }
    }
    spin_unlock(&udp_lock);
    if (queued && udp_event_ready) irq_event_signal(&udp_event);
    if (queued) poll_notify();
    if (!queued) kfree(packet);
    return UDP_DELIVERY_HANDLED;
}

/* The right edge stays fixed as data arrives and advances only on a useful
 * application read (or a bounded small-window override). */
static uint32_t tcp_receive_window(const tcp_socket_t *sock)
{
    if (sock->state == TCP_SYN_SENT) return TCP_UNSCALED_WINDOW;
    uint32_t room = sock->rcv_adv_right - sock->rcv_nxt;
    if (room > TCP_RECEIVE_BYTES) return 0;
    if (!sock->receive_window_scale && room > TCP_UNSCALED_WINDOW)
        return TCP_UNSCALED_WINDOW;
    return room;
}

/* Build a segment from a control-block snapshot while tcp_lock is held.
 * The driver send happens only after the lock has been released. */
static size_t tcp_frame(uint8_t *frame, const tcp_socket_t *sock,
                        uint32_t seq, uint8_t flags,
                        const uint8_t *data, size_t bytes)
{
    bool offer_scale = (flags & TCP_SYN) &&
        (sock->state == TCP_SYN_SENT || sock->receive_window_scale);
    bool offer_sack = (flags & TCP_SYN) &&
        (sock->state == TCP_SYN_SENT || sock->sack_permitted);
    size_t options = (flags & TCP_SYN) ?
        4 + (offer_scale ? 3 : 0) + (offer_sack ? 2 : 0) : 0;
    size_t tcp_header = 20 + ((options + 3) & ~3U);
    ethernet_header(frame, sock->remote_mac, ETH_IPV4, sock->generation);
    uint8_t *ip = frame + 14;
    memset(ip, 0, 20 + tcp_header);
    ip[0] = 0x45;
    put16(ip + 2, 20 + tcp_header + bytes);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = IP_TCP;
    put32(ip + 12, sock->local_ip);
    put32(ip + 16, sock->remote_ip);
    put16(ip + 10, checksum(ip, 20));
    uint8_t *tcp = ip + 20;
    put16(tcp, sock->local_port);
    put16(tcp + 2, sock->remote_port);
    put32(tcp + 4, seq);
    put32(tcp + 8, sock->rcv_nxt);
    tcp[12] = tcp_header << 2;
    tcp[13] = flags;
    uint32_t window = tcp_receive_window(sock);
    if (!(flags & TCP_SYN)) window >>= sock->receive_window_scale;
    put16(tcp + 14, (uint16_t)window);
    if (flags & TCP_URG)
        put16(tcp + 18, (uint16_t)(sock->snd_up - seq));
    if (flags & TCP_SYN) {
        tcp[20] = 2; tcp[21] = 4;
        put16(tcp + 22, TCP_MSS_MAX);
        size_t at = 24;
        if (offer_scale) {
            tcp[at++] = 3; tcp[at++] = 3;
            tcp[at++] = TCP_RECEIVE_SCALE;
        }
        if (offer_sack) {
            tcp[at++] = TCP_OPT_SACK_PERMITTED;
            tcp[at++] = 2;
        } else if (offer_scale) {
            tcp[at] = 1; /* Preserve the existing NOP padding. */
        }
    }
    if (bytes) memcpy(tcp + tcp_header, data, bytes);
    put16(tcp + 16, tcp_checksum(sock->local_ip, sock->remote_ip,
                                 tcp, tcp_header + bytes));
    return 14 + 20 + tcp_header + bytes;
}

/* Parse all SYN options: MSS may precede Window Scale, and unknown well-formed
 * options must not prevent either option from being found. */
typedef struct tcp_syn_options {
    uint16_t mss;
    uint8_t window_scale, scale_present, sack_permitted;
} tcp_syn_options_t;

static tcp_syn_options_t tcp_syn_options(const uint8_t *tcp,
                                         size_t header_bytes)
{
    tcp_syn_options_t options = {.mss = 536};
    for (size_t at = 20; at < header_bytes;) {
        uint8_t kind = tcp[at];
        if (!kind) break;
        if (kind == 1) { at++; continue; }
        if (at + 2 > header_bytes) break;
        uint8_t length = tcp[at + 1];
        if (length < 2 || at + length > header_bytes) break;
        if (kind == 2 && length == 4) {
            uint16_t offered = be16(tcp + at + 2);
            if (offered) options.mss = offered;
        } else if (kind == 3 && length == 3) {
            options.window_scale = tcp[at + 2] > 14 ? 14 : tcp[at + 2];
            options.scale_present = 1;
        } else if (kind == TCP_OPT_SACK_PERMITTED && length == 2) {
            options.sack_permitted = 1;
        }
        at += length;
    }
    if (options.mss > TCP_MSS_MAX) options.mss = TCP_MSS_MAX;
    return options;
}

/* RFC 9293's receive-window test uses sequence-space length, including FIN.
 * An out-of-window ACK must not change SND.WND or deliver its payload. */
static bool tcp_sequence_acceptable(const tcp_socket_t *sock,
                                    uint32_t sequence, size_t segment_bytes)
{
    uint32_t window = tcp_receive_window(sock);
    if (!window) return !segment_bytes && sequence == sock->rcv_nxt;
    if (!segment_bytes)
        return (uint32_t)(sequence - sock->rcv_nxt) < window;
    return (uint32_t)(sequence - sock->rcv_nxt) < window ||
           (uint32_t)(sequence + segment_bytes - 1 - sock->rcv_nxt) < window;
}

/* The receive ring also holds out-of-order bytes at their future positions.
 * rx_count only exposes its contiguous prefix to tcp_recv; the bitmap keeps
 * the holes distinct from bytes already received. The advertised window
 * therefore has a fixed right edge until the application consumes data. */
static bool tcp_rx_marked(const tcp_socket_t *sock, size_t index)
{
    return (sock->rx_pending[index / 8] & (1U << (index % 8))) != 0;
}

typedef struct tcp_sack_block {
    uint32_t left, right;
} tcp_sack_block_t;

/* The out-of-order bitmap is the receiver scoreboard. RFC 2018 puts the
 * newest contiguous block first; the remaining blocks describe older holes. */
static unsigned tcp_sack_blocks(const tcp_socket_t *sock,
                                tcp_sack_block_t blocks[TCP_SACK_MAX_BLOCKS])
{
    uint32_t window = tcp_receive_window(sock);
    size_t base = (sock->rx_head + sock->rx_count) % TCP_RECEIVE_BYTES;
    unsigned count = 0;
    if ((int32_t)(sock->sack_recent - sock->rcv_nxt) > 0 &&
        sock->sack_recent - sock->rcv_nxt <= window) {
        uint32_t at = sock->sack_recent - sock->rcv_nxt - 1;
        if (tcp_rx_marked(sock, (base + at) % TCP_RECEIVE_BYTES)) {
            uint32_t left = at, right = at + 1;
            while (left && tcp_rx_marked(sock,
                   (base + left - 1) % TCP_RECEIVE_BYTES)) left--;
            while (right < window && tcp_rx_marked(sock,
                   (base + right) % TCP_RECEIVE_BYTES)) right++;
            blocks[count++] = (tcp_sack_block_t){
                sock->rcv_nxt + left, sock->rcv_nxt + right};
        }
    }
    for (uint32_t at = 0; at < window && count < TCP_SACK_MAX_BLOCKS;) {
        if (!tcp_rx_marked(sock, (base + at) % TCP_RECEIVE_BYTES)) {
            at++;
            continue;
        }
        uint32_t left = at;
        do { at++; } while (at < window && tcp_rx_marked(sock,
                          (base + at) % TCP_RECEIVE_BYTES));
        if (count && sock->rcv_nxt + left == blocks[0].left) continue;
        blocks[count++] = (tcp_sack_block_t){
            sock->rcv_nxt + left, sock->rcv_nxt + at};
    }
    return count;
}

static size_t tcp_sack_ack_frame(uint8_t *frame, const tcp_socket_t *sock)
{
    size_t bytes = tcp_frame(frame, sock, sock->snd_nxt, TCP_ACK, NULL, 0);
    if (!sock->sack_permitted) return bytes;
    tcp_sack_block_t blocks[TCP_SACK_MAX_BLOCKS];
    unsigned count = tcp_sack_blocks(sock, blocks);
    if (!count) return bytes;
    uint8_t *ip = frame + 14, *tcp = ip + 20;
    size_t option_bytes = 2 + 8 * count;
    size_t header_bytes = 20 + ((option_bytes + 3) & ~3U);
    memset(tcp + 20, 0, header_bytes - 20);
    tcp[20] = TCP_OPT_SACK;
    tcp[21] = option_bytes;
    for (unsigned i = 0; i < count; i++) {
        put32(tcp + 22 + 8 * i, blocks[i].left);
        put32(tcp + 26 + 8 * i, blocks[i].right);
    }
    tcp[12] = header_bytes << 2;
    put16(ip + 2, 20 + header_bytes);
    put16(ip + 10, 0);
    put16(ip + 10, checksum(ip, 20));
    put16(tcp + 16, 0);
    put16(tcp + 16, tcp_checksum(sock->local_ip, sock->remote_ip,
                                 tcp, header_bytes));
    return 14 + 20 + header_bytes;
}

/* Incoming SACK blocks are hints. Ignore any range outside the bytes we
 * retained and sent; only cumulative ACKs release the send buffer. */
static void tcp_sack_update(tcp_socket_t *sock, const uint8_t *tcp,
                            size_t header_bytes, uint32_t ack)
{
    tcp_tx_state_t *tx = &sock->tx;
    if (!sock->sack_permitted || !sock->sending || !tx->sack_bitmap)
        return;
    for (size_t at = 20; at < header_bytes;) {
        uint8_t kind = tcp[at];
        if (!kind) break;
        if (kind == 1) { at++; continue; }
        if (at + 2 > header_bytes) break;
        uint8_t length = tcp[at + 1];
        if (length < 2 || at + length > header_bytes) break;
        if (kind == TCP_OPT_SACK && length >= 10 &&
            (length - 2) % 8 == 0) {
            for (size_t offset = 2; offset < length; offset += 8) {
                uint32_t left = be32(tcp + at + offset);
                uint32_t right = be32(tcp + at + offset + 4);
                if ((int32_t)(left - ack) < 0 ||
                    (int32_t)(right - left) <= 0 ||
                    (int32_t)(right - sock->snd_nxt) > 0 ||
                    right - left > TCP_TX_BUFFER_BYTES)
                    continue;
                tcp_tx_bitmap_fill(tx->sack_bitmap, left, right - left, true);
                if ((int32_t)(right - tx->sack_highest) > 0)
                    tx->sack_highest = right;
            }
        }
        at += length;
    }
}

/* RFC 6675's loss evidence: three discontiguous SACK ranges above a hole,
 * or more than two MSS worth of SACKed bytes. The retransmit bitmap prevents
 * one recovery round from repeatedly choosing the same hole. */
static bool tcp_sack_find_lost(const tcp_socket_t *sock,
                               uint32_t *first, uint32_t *length)
{
    const tcp_tx_state_t *tx = &sock->tx;
    if (!sock->sack_permitted || !tx->sack_bitmap || !sock->remote_mss)
        return false;
    uint32_t high = tx->sack_highest;
    if ((int32_t)(high - sock->snd_una) <= 0) return false;
    uint32_t candidate = sock->snd_una;
    while ((int32_t)(high - candidate) > 0 &&
           (tcp_tx_bit(tx->sack_bitmap, candidate) ||
            tcp_tx_bit(tx->retransmit_bitmap, candidate)))
        candidate++;
    if ((int32_t)(high - candidate) <= 0) return false;
    unsigned runs = 0;
    uint32_t sacked_bytes = 0;
    bool in_run = false;
    for (uint32_t at = candidate + 1; (int32_t)(high - at) > 0; at++) {
        bool sacked = tcp_tx_bit(tx->sack_bitmap, at);
        if (sacked) {
            sacked_bytes++;
            if (!in_run) runs++;
        }
        in_run = sacked;
        if (runs >= 3 || sacked_bytes > 2U * sock->remote_mss) break;
    }
    if (runs < 3 && sacked_bytes <= 2U * sock->remote_mss)
        return false;
    uint32_t end = candidate;
    while ((int32_t)(high - end) > 0 && end - candidate < sock->remote_mss &&
           !tcp_tx_bit(tx->sack_bitmap, end) &&
           !tcp_tx_bit(tx->retransmit_bitmap, end))
        end++;
    *first = candidate;
    *length = end - candidate;
    return *length != 0;
}

/* After proven losses and new data, RFC 6675 NextSeg may retransmit a hole
 * below the highest SACK even if it has too little evidence for IsLost. */
static bool tcp_sack_find_uncertain(const tcp_socket_t *sock,
                                    uint32_t *first, uint32_t *length)
{
    const tcp_tx_state_t *tx = &sock->tx;
    uint32_t high = tx->sack_highest;
    if ((int32_t)(high - sock->snd_una) <= 0) return false;
    uint32_t candidate = sock->snd_una;
    while ((int32_t)(high - candidate) > 0 &&
           (tcp_tx_bit(tx->sack_bitmap, candidate) ||
            tcp_tx_bit(tx->retransmit_bitmap, candidate)))
        candidate++;
    if ((int32_t)(high - candidate) <= 0) return false;
    uint32_t end = candidate;
    while ((int32_t)(high - end) > 0 && end - candidate < sock->remote_mss &&
           !tcp_tx_bit(tx->sack_bitmap, end) &&
           !tcp_tx_bit(tx->retransmit_bitmap, end))
        end++;
    *first = candidate;
    *length = end - candidate;
    return *length != 0;
}

/* A single rescue segment keeps an otherwise stalled ACK clock moving. It
 * contains the highest outstanding byte neither SACKed nor retransmitted
 * in this recovery round, within the peer window. */
static bool tcp_sack_find_rescue(const tcp_socket_t *sock,
                                 uint32_t *first, uint32_t *length)
{
    const tcp_tx_state_t *tx = &sock->tx;
    if (sock->sack_rescue_sent ||
        (int32_t)(sock->snd_una - sock->sack_rescue_after) <= 0)
        return false;
    uint32_t flight = sock->snd_nxt - sock->snd_una;
    uint32_t visible = flight < sock->remote_window ?
                       flight : sock->remote_window;
    if (!visible) return false;
    uint32_t at = sock->snd_una + visible;
    while (at != sock->snd_una) {
        at--;
        if (!tcp_tx_bit(tx->sack_bitmap, at) &&
            !tcp_tx_bit(tx->retransmit_bitmap, at)) break;
    }
    if (at == sock->snd_una &&
        (tcp_tx_bit(tx->sack_bitmap, at) ||
         tcp_tx_bit(tx->retransmit_bitmap, at)))
        return false;
    uint32_t end = at + 1, start = end;
    while (start != sock->snd_una && end - start < sock->remote_mss &&
           !tcp_tx_bit(tx->sack_bitmap, start - 1) &&
           !tcp_tx_bit(tx->retransmit_bitmap, start - 1))
        start--;
    *first = start;
    *length = end - start;
    return *length != 0;
}

/* Estimate bytes still in the network during SACK recovery. Scan backwards
 * once: the number of SACK runs and bytes above each hole supplies IsLost,
 * while the retransmit bitmap accounts for copies sent during recovery.
 * Cumulative ACKs alone release the retained data. */
static uint32_t tcp_sack_pipe(const tcp_socket_t *sock)
{
    const tcp_tx_state_t *tx = &sock->tx;
    uint32_t pipe = 0, sacked_bytes = 0;
    unsigned runs = 0;
    bool in_sack_run = false;
    for (uint32_t at = sock->snd_nxt; at != sock->snd_una;) {
        at--;
        if (tcp_tx_bit(tx->sack_bitmap, at)) {
            sacked_bytes++;
            if (!in_sack_run) runs++;
            in_sack_run = true;
            continue;
        }
        in_sack_run = false;
        if (runs < 3 && sacked_bytes <= 2U * sock->remote_mss)
            pipe++;
        if (tcp_tx_bit(tx->retransmit_bitmap, at)) pipe++;
    }
    return pipe;
}

/* Enter recovery on either three duplicate ACKs or sufficient SACK loss
 * evidence. The no-SACK path keeps NewReno's inflated congestion window. */
static void tcp_enter_fast_recovery(tcp_socket_t *sock)
{
    uint32_t flight = sock->snd_nxt - sock->snd_una;
    uint32_t minimum = 2U * sock->remote_mss;
    sock->limited_transmit = 0;
    sock->ssthresh = flight / 2 > minimum ? flight / 2 : minimum;
    sock->recover_seq = sock->snd_nxt;
    sock->cwnd = sock->ssthresh + 3U * sock->remote_mss;
    if (sock->cwnd > TCP_CWND_MAX) sock->cwnd = TCP_CWND_MAX;
    sock->ca_acked = 0;
    sock->fast_recovery = 1;
    sock->sack_recovery_active = sock->sack_permitted &&
        sock->tx.sack_bitmap &&
        (int32_t)(sock->tx.sack_highest - sock->snd_una) > 0;
    sock->sack_rescue_sent = 0;
    sock->sack_rescue_after = sock->snd_una;
    /* A new recovery round starts without old retransmissions in pipe.
     * SACK hints for still-outstanding data remain advisory. */
    if (sock->sack_permitted && sock->tx.retransmit_bitmap)
        memset(sock->tx.retransmit_bitmap, 0, TCP_TX_BITMAP_BYTES);
    sock->fast_retransmit_pending = 1;
    sock->fast_retransmit_forced = 1;
    sock->rtt_pending = 0; /* Karn: no sample across retries. */
}

static bool tcp_unread_data(const tcp_socket_t *sock)
{
    if (sock->rx_count) return true;
    for (size_t i = 0; i < sizeof(sock->rx_pending); i++)
        if (sock->rx_pending[i]) return true;
    return false;
}

static void tcp_rx_set(tcp_socket_t *sock, size_t index, bool present)
{
    uint8_t mask = 1U << (index % 8);
    if (present) sock->rx_pending[index / 8] |= mask;
    else sock->rx_pending[index / 8] &= (uint8_t)~mask;
}

static void tcp_receive_data(tcp_socket_t *sock, uint32_t sequence,
                             const uint8_t *data, size_t bytes,
                             bool fin)
{
    if (sock->peer_fin) return;
    size_t skipped = 0;
    if ((int32_t)(sequence - sock->rcv_nxt) < 0)
        skipped = sock->rcv_nxt - sequence;
    if (skipped < bytes) {
        uint32_t gap = sequence + (uint32_t)skipped - sock->rcv_nxt;
        size_t window = tcp_receive_window(sock);
        if (gap < window) {
            size_t accepted = bytes - skipped;
            if (accepted > window - gap) accepted = window - gap;
            if (gap && accepted)
                sock->sack_recent = sequence + (uint32_t)skipped + accepted;
            size_t base = (sock->rx_head + sock->rx_count) %
                          TCP_RECEIVE_BYTES;
            for (size_t n = 0; n < accepted; n++) {
                size_t index = (base + gap + n) % TCP_RECEIVE_BYTES;
                if (!tcp_rx_marked(sock, index)) {
                    sock->rx[index] = data[skipped + n];
                    tcp_rx_set(sock, index, true);
                }
            }
        }
    }
    if (fin) {
        uint32_t fin_seq = sequence + (uint32_t)bytes;
        uint32_t gap = fin_seq - sock->rcv_nxt;
        if ((int32_t)gap >= 0 &&
            gap < tcp_receive_window(sock)) {
            sock->rx_fin_seq = fin_seq;
            sock->rx_fin_pending = 1;
        }
    }
    while (sock->rx_count < TCP_RECEIVE_BYTES) {
        size_t index = (sock->rx_head + sock->rx_count) %
                       TCP_RECEIVE_BYTES;
        if (!tcp_rx_marked(sock, index)) break;
        tcp_rx_set(sock, index, false);
        sock->rx_count++;
        sock->rcv_nxt++;
    }
    if (sock->rx_fin_pending && sock->rcv_nxt == sock->rx_fin_seq) {
        sock->rx_fin_pending = 0;
        sock->rcv_nxt++;
        sock->peer_fin = 1;
        if (sock->state == TCP_ESTABLISHED)
            sock->state = TCP_CLOSE_WAIT;
    }
    uint32_t advertised = tcp_receive_window(sock);
    if (advertised < TCP_RX_UPDATE_THRESHOLD &&
        TCP_RECEIVE_BYTES - sock->rx_count > advertised &&
        !sock->rcv_update_pending_at)
        sock->rcv_update_pending_at = hpet_counter_now();
}

/* RFC 1191 describes lower MTU plateaus for routers that send the older
 * Fragmentation Needed error with a zero Next-Hop MTU field. */
static uint16_t ipv4_older_pmtu_step(uint16_t quoted_bytes)
{
    static const uint16_t plateaus[] = {1492, 1006, 576, 508, 296, 68};
    for (unsigned i = 0; i < sizeof(plateaus) / sizeof(plateaus[0]); i++)
        if (plateaus[i] < quoted_bytes) return plateaus[i];
    return 68;
}

/* Called with udp_lock held. An unknown path starts at the link MTU; this
 * is an estimate, not a promise that a remote path can carry that size. */
static uint16_t udp_path_mtu_locked(uint32_t destination,
                                    uint32_t generation, uint64_t now)
{
    for (unsigned i = 0; i < UDP_PMTU_CACHE_ENTRIES; i++) {
        udp_path_mtu_t *entry = &udp_path_mtus[i];
        if (entry->destination == destination &&
            entry->generation == generation &&
            hpet_elapsed_ms(entry->learned_at, now) < UDP_PMTU_LIFETIME_MS)
            return entry->mtu;
    }
    return IPV4_INTERFACE_MTU;
}

static void udp_lower_path_mtu_locked(uint32_t destination,
                                      uint32_t generation, uint16_t mtu,
                                      uint64_t now)
{
    udp_path_mtu_t *vacant = NULL;
    udp_path_mtu_t *oldest = &udp_path_mtus[0];
    for (unsigned i = 0; i < UDP_PMTU_CACHE_ENTRIES; i++) {
        udp_path_mtu_t *entry = &udp_path_mtus[i];
        if (entry->destination == destination &&
            entry->generation == generation &&
            hpet_elapsed_ms(entry->learned_at, now) < UDP_PMTU_LIFETIME_MS) {
            if (mtu < entry->mtu) entry->mtu = mtu;
            entry->learned_at = now;
            return;
        }
        if (!entry->destination || entry->generation != generation ||
            hpet_elapsed_ms(entry->learned_at, now) >= UDP_PMTU_LIFETIME_MS) {
            if (!vacant) vacant = entry;
            continue;
        }
        if (hpet_elapsed_ms(entry->learned_at, now) >
            hpet_elapsed_ms(oldest->learned_at, now))
            oldest = entry;
    }
    *(vacant ? vacant : oldest) = (udp_path_mtu_t){
        .destination = destination, .generation = generation,
        .mtu = mtu, .learned_at = now
    };
}

/* RFC 9293 CLOSED/LISTEN reset form. Do not allocate a socket in the packet
 * path or answer a received reset with another reset. */
static size_t tcp_refuse_segment(uint8_t *frame, const uint8_t *ip,
                                 const uint8_t *incoming_tcp,
                                 size_t incoming_header, size_t incoming_bytes,
                                 uint32_t generation)
{
    uint32_t source_ip = be32(ip + 12), local_ip = be32(ip + 16);
    ethernet_header(frame, ip - 8, ETH_IPV4, generation);
    uint8_t *out_ip = frame + 14;
    memset(out_ip, 0, 40);
    out_ip[0] = 0x45;
    put16(out_ip + 2, 40);
    put16(out_ip + 6, 0x4000);
    out_ip[8] = 64;
    out_ip[9] = IP_TCP;
    put32(out_ip + 12, local_ip);
    put32(out_ip + 16, source_ip);
    put16(out_ip + 10, checksum(out_ip, 20));
    uint8_t *out_tcp = out_ip + 20;
    put16(out_tcp, be16(incoming_tcp + 2));
    put16(out_tcp + 2, be16(incoming_tcp));
    out_tcp[12] = 5 << 4;
    if (incoming_tcp[13] & TCP_ACK) {
        put32(out_tcp + 4, be32(incoming_tcp + 8));
        out_tcp[13] = TCP_RST;
    } else {
        uint32_t consumed = incoming_bytes - incoming_header;
        if (incoming_tcp[13] & TCP_SYN) consumed++;
        if (incoming_tcp[13] & TCP_FIN) consumed++;
        put32(out_tcp + 8, be32(incoming_tcp + 4) + consumed);
        out_tcp[13] = TCP_RST | TCP_ACK;
    }
    put16(out_tcp + 16, tcp_checksum(local_ip, source_ip, out_tcp, 20));
    return 14 + 40;
}

/* A completed active close retains only the wire identity and sequence
 * numbers, leaving active TCP slots available for new connections. These
 * helpers run with tcp_lock held. */
static void tcp_time_wait_store_record(tcp_time_wait_t record)
{
    uint64_t now = hpet_counter_now();
    tcp_time_wait_t *selected = &tcp_time_wait[0];
    for (unsigned i = 0; i < TCP_TIME_WAIT_SLOTS; i++) {
        tcp_time_wait_t *entry = &tcp_time_wait[i];
        if (!entry->valid ||
            hpet_elapsed_ms(entry->started_at, now) >= TCP_TIME_WAIT_MS) {
            selected = entry;
            break;
        }
        if (hpet_elapsed_ms(entry->started_at, now) >
            hpet_elapsed_ms(selected->started_at, now))
            selected = entry;
    }
    record.started_at = now;
    record.valid = 1;
    *selected = record;
}

static void tcp_time_wait_store(const tcp_socket_t *sock)
{
    tcp_time_wait_store_record((tcp_time_wait_t){
        .local_ip = sock->local_ip, .remote_ip = sock->remote_ip,
        .generation = sock->generation,
        .local_port = sock->local_port, .remote_port = sock->remote_port,
        .snd_nxt = sock->snd_nxt, .rcv_nxt = sock->rcv_nxt
    });
}

static void tcp_fin_wait2_store(const tcp_socket_t *sock)
{
    uint64_t now = hpet_counter_now();
    tcp_time_wait_t *selected = &tcp_fin_wait2[0];
    for (unsigned i = 0; i < TCP_FIN_WAIT2_SLOTS; i++) {
        tcp_time_wait_t *entry = &tcp_fin_wait2[i];
        if (!entry->valid || entry->generation != sock->generation ||
            hpet_elapsed_ms(entry->started_at, now) >=
                TCP_FIN_WAIT2_ORPHAN_MS) {
            selected = entry;
            break;
        }
        if (hpet_elapsed_ms(entry->started_at, now) >
            hpet_elapsed_ms(selected->started_at, now))
            selected = entry;
    }
    *selected = (tcp_time_wait_t){
        .local_ip = sock->local_ip, .remote_ip = sock->remote_ip,
        .generation = sock->generation,
        .local_port = sock->local_port, .remote_port = sock->remote_port,
        .snd_nxt = sock->snd_nxt, .rcv_nxt = sock->rcv_nxt,
        .started_at = now, .valid = 1
    };
}

static tcp_time_wait_t *tcp_fin_wait2_find(uint32_t local_ip,
                                           uint16_t local_port,
                                           uint32_t remote_ip,
                                           uint16_t remote_port,
                                           uint32_t generation)
{
    uint64_t now = hpet_counter_now();
    for (unsigned i = 0; i < TCP_FIN_WAIT2_SLOTS; i++) {
        tcp_time_wait_t *entry = &tcp_fin_wait2[i];
        if (!entry->valid) continue;
        if (entry->generation != generation ||
            hpet_elapsed_ms(entry->started_at, now) >=
                TCP_FIN_WAIT2_ORPHAN_MS) {
            entry->valid = 0;
            continue;
        }
        if (entry->local_ip == local_ip &&
            entry->local_port == local_port &&
            entry->remote_ip == remote_ip &&
            entry->remote_port == remote_port)
            return entry;
    }
    return NULL;
}

static tcp_time_wait_t *tcp_time_wait_find(uint32_t local_ip,
                                           uint16_t local_port,
                                           uint32_t remote_ip,
                                           uint16_t remote_port,
                                           uint32_t generation)
{
    uint64_t now = hpet_counter_now();
    for (unsigned i = 0; i < TCP_TIME_WAIT_SLOTS; i++) {
        tcp_time_wait_t *entry = &tcp_time_wait[i];
        if (!entry->valid) continue;
        if (hpet_elapsed_ms(entry->started_at, now) >= TCP_TIME_WAIT_MS) {
            entry->valid = 0;
            continue;
        }
        if (entry->generation == generation &&
            entry->local_ip == local_ip &&
            entry->local_port == local_port &&
            entry->remote_ip == remote_ip &&
            entry->remote_port == remote_port)
            return entry;
    }
    return NULL;
}

static size_t tcp_record_reply(uint8_t *frame, const uint8_t *incoming_ip,
                               const tcp_time_wait_t *entry, uint8_t flags)
{
    ethernet_header(frame, incoming_ip - 8, ETH_IPV4,
                    entry->generation);
    uint8_t *ip = frame + 14;
    memset(ip, 0, 40);
    ip[0] = 0x45;
    put16(ip + 2, 40);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = IP_TCP;
    put32(ip + 12, entry->local_ip);
    put32(ip + 16, entry->remote_ip);
    put16(ip + 10, checksum(ip, 20));
    uint8_t *tcp = ip + 20;
    put16(tcp, entry->local_port);
    put16(tcp + 2, entry->remote_port);
    put32(tcp + 4, entry->snd_nxt);
    put32(tcp + 8, entry->rcv_nxt);
    tcp[12] = 5 << 4;
    tcp[13] = flags;
    put16(tcp + 16, tcp_checksum(entry->local_ip, entry->remote_ip,
                                 tcp, 20));
    return 14 + 40;
}

static void receive_tcp(const uint8_t *ip, size_t header_bytes, size_t total,
                        uint32_t generation)
{
    const uint8_t *tcp = ip + header_bytes;
    size_t bytes = total - header_bytes;
    if (bytes < 20 || !be16(tcp) || !be16(tcp + 2) ||
        (tcp[12] >> 4) < 5 || (size_t)(tcp[12] >> 4) * 4 > bytes ||
        tcp_checksum(be32(ip + 12), be32(ip + 16), tcp, bytes))
        return;
    size_t tcp_header = (tcp[12] >> 4) * 4;
    uint32_t seq = be32(tcp + 4), ack = be32(tcp + 8);
    uint8_t flags = tcp[13];
    uint8_t reply[14 + 20 + 60];
    size_t reply_bytes = 0;
    uint32_t source_ip = be32(ip + 12), local_ip = be32(ip + 16);
    uint16_t source_port = be16(tcp), local_port = be16(tcp + 2);

    spin_lock(&tcp_lock);
    tcp_socket_t *sock = NULL, *listener = NULL;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        tcp_socket_t *candidate = tcp_sockets[i];
        if (!candidate || candidate->local_port != local_port) continue;
        if (candidate->state == TCP_LISTEN) {
            if ((candidate->generation &&
                 candidate->generation != generation) ||
                (candidate->local_ip && candidate->local_ip != local_ip))
                continue;
        } else if (candidate->generation != generation ||
                   candidate->local_ip != local_ip) continue;
        if (candidate->state == TCP_LISTEN) {
            listener = candidate;
            for (unsigned j = 0; j < TCP_LISTEN_BACKLOG; j++) {
                tcp_socket_t *pending = candidate->pending[j];
                if (pending && pending->state == TCP_SYN_RECEIVED &&
                    hpet_elapsed_ms(pending->handshake_started,
                                    hpet_counter_now()) >= TCP_SYN_FAILURE_MS)
                    pending->state = TCP_CLOSED;
                if (pending && pending->state != TCP_CLOSED &&
                    pending->generation == generation &&
                    pending->local_ip == local_ip &&
                    pending->remote_ip == source_ip &&
                    pending->remote_port == source_port) {
                    sock = pending;
                    break;
                }
            }
            if (sock) break;
        } else if (candidate->remote_ip == source_ip &&
                   candidate->remote_port == source_port) {
            sock = candidate;
            break;
        }
    }
    tcp_time_wait_t *finwait = !sock ? tcp_fin_wait2_find(
        local_ip, local_port, source_ip, source_port, generation) : NULL;
    if (finwait) {
        size_t data_bytes = bytes - tcp_header;
        if ((flags & TCP_RST) && seq == finwait->rcv_nxt) {
            finwait->valid = 0;
        } else if (flags & (TCP_RST | TCP_SYN)) {
            /* Preserve this tuple until the peer closes or the bound ends. */
        } else if (data_bytes &&
                   (int32_t)(seq + (uint32_t)data_bytes -
                             finwait->rcv_nxt) > 0) {
            /* The application released the receive side; new bytes cannot
             * be delivered, so do not ACK and silently discard them. */
            reply_bytes = tcp_record_reply(reply, ip, finwait,
                                           TCP_RST | TCP_ACK);
            finwait->valid = 0;
        } else if ((flags & TCP_FIN) &&
                   seq + (uint32_t)data_bytes == finwait->rcv_nxt) {
            finwait->rcv_nxt++;
            reply_bytes = tcp_record_reply(reply, ip, finwait, TCP_ACK);
            tcp_time_wait_store_record(*finwait);
            finwait->valid = 0;
        } else if (data_bytes || (flags & TCP_FIN)) {
            reply_bytes = tcp_record_reply(reply, ip, finwait, TCP_ACK);
        }
        goto tcp_received;
    }
    tcp_time_wait_t *closed = !sock ? tcp_time_wait_find(
        local_ip, local_port, source_ip, source_port, generation) : NULL;
    if (closed) {
        /* The peer may have missed our final ACK. Ignore old ACK/RST/SYN
         * traffic, but acknowledge a repeated FIN and restart 2 MSL. */
        if ((flags & TCP_FIN) && !(flags & (TCP_RST | TCP_SYN)) &&
            seq + (uint32_t)(bytes - tcp_header) + 1 == closed->rcv_nxt) {
            reply_bytes = tcp_record_reply(reply, ip, closed, TCP_ACK);
            closed->started_at = hpet_counter_now();
        }
        goto tcp_received;
    }
    if (!sock &&
        (flags & (TCP_SYN | TCP_ACK | TCP_RST | TCP_FIN)) == TCP_SYN) {
        tcp_socket_t *pending = NULL;
        if (listener) {
            for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++) {
                tcp_socket_t *candidate = listener->pending[i];
                if (candidate->state == TCP_CLOSED) {
                    pending = candidate;
                    break;
                }
            }
        }
        bool free_slot = false;
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
            if (!tcp_sockets[i]) free_slot = true;
        /* A full listener drops the SYN so the peer can retry after an
         * accept or a half-open handshake expires. */
        if (pending && free_slot) {
            /* The ring contents are ignored while rx_count is zero. Reset
             * metadata and the out-of-order bitmap. */
            memset(pending, 0, offsetof(tcp_socket_t, rx));
            pending->local_ip = local_ip;
            pending->local_port = local_port;
            pending->remote_ip = source_ip;
            pending->remote_port = source_port;
            pending->generation = generation;
            memcpy(pending->remote_mac, ip - 8, 6);
            pending->remote_window = be16(tcp + 14);
            pending->max_window = pending->remote_window;
            tcp_syn_options_t options = tcp_syn_options(tcp, tcp_header);
            pending->remote_mss = options.mss;
            pending->sack_permitted = options.sack_permitted;
            if (options.scale_present) {
                pending->send_window_scale = options.window_scale;
                pending->receive_window_scale = TCP_RECEIVE_SCALE;
            }
            pending->rto_ms = TCP_RTO_MIN_MS;
            pending->data_failure_ms = TCP_DATA_FAILURE_MS;
            pending->cwnd = tcp_initial_cwnd(pending->remote_mss);
            pending->ssthresh = TCP_CWND_MAX;
            pending->snd_una = (uint32_t)hpet_counter_now() ^
                               source_ip ^ ((uint32_t)source_port << 16);
            pending->recover_seq = pending->snd_una;
            pending->snd_nxt = pending->snd_una + 1;
            pending->rcv_nxt = seq + 1;
            pending->sack_recent = pending->rcv_nxt;
            pending->rcv_adv_right = pending->rcv_nxt +
                                     TCP_UNSCALED_WINDOW;
            pending->handshake_started = hpet_counter_now();
            pending->syn_last_sent_at = pending->handshake_started;
            pending->rtt_sent_at = pending->handshake_started;
            pending->rtt_seq = pending->snd_nxt;
            pending->rtt_pending = 1;
            pending->state = TCP_SYN_RECEIVED;
            reply_bytes = tcp_frame(reply, pending, pending->snd_una,
                                    TCP_SYN | TCP_ACK, NULL, 0);
        } else if (!listener && !(ip[-14] & 1))
            reply_bytes = tcp_refuse_segment(reply, ip, tcp,
                                              tcp_header, bytes, generation);
        goto tcp_received;
    }
    if (!sock || sock->state == TCP_CLOSED) {
        /* LISTEN discards a segment without ACK or SYN; CLOSED resets it. */
        if (!(flags & TCP_RST) && !(ip[-14] & 1) &&
            (sock || !listener || (flags & TCP_ACK)))
            reply_bytes = tcp_refuse_segment(reply, ip, tcp,
                                              tcp_header, bytes, generation);
        goto tcp_received;
    }
    if (sock->state == TCP_SYN_RECEIVED) {
        if ((flags & TCP_SYN) && !(flags & TCP_ACK) &&
            seq + 1 == sock->rcv_nxt) {
            sock->syn_retransmitted = 1;
            sock->rtt_pending = 0;
            sock->syn_last_sent_at = hpet_counter_now();
            reply_bytes = tcp_frame(reply, sock, sock->snd_una,
                                    TCP_SYN | TCP_ACK, NULL, 0);
            goto tcp_received;
        }
        if ((flags & TCP_RST) && seq == sock->rcv_nxt) {
            sock->reset = 1;
            sock->state = TCP_CLOSED;
            goto tcp_received;
        }
        if ((flags & TCP_ACK) && !(flags & (TCP_SYN | TCP_RST)) &&
            seq == sock->rcv_nxt && ack != sock->snd_nxt) {
            reply_bytes = tcp_refuse_segment(reply, ip, tcp,
                                              tcp_header, bytes, generation);
            goto tcp_received;
        }
        if (!(flags & TCP_ACK) || (flags & TCP_SYN) ||
            ack != sock->snd_nxt || seq != sock->rcv_nxt)
            goto tcp_received;
        sock->snd_una = ack;
        if (sock->receive_window_scale) {
            sock->rcv_adv_right = sock->rcv_nxt + TCP_RECEIVE_BYTES;
            reply_bytes = tcp_sack_ack_frame(reply, sock);
        }
        if (sock->rtt_pending)
            tcp_rto_sample(sock, hpet_counter_now());
        sock->rto_retries = 0;
        sock->remote_window =
            (uint32_t)be16(tcp + 14) << sock->send_window_scale;
        if (sock->max_window < sock->remote_window)
            sock->max_window = sock->remote_window;
        sock->snd_wl1 = seq;
        sock->snd_wl2 = ack;
        if (sock->syn_retransmitted) {
            sock->cwnd = sock->remote_mss;
            /* RFC 6298 section 5.7: a SYN/ACK RTO below three seconds
             * must not become the first data retransmission deadline. */
            if (sock->rto_ms < 3000) sock->rto_ms = 3000;
        }
        sock->state = TCP_ESTABLISHED;
    }
    if (sock->state == TCP_SYN_SENT) {
        if ((flags & TCP_ACK) && ack != sock->snd_nxt) {
            if (!(flags & TCP_RST))
                reply_bytes = tcp_refuse_segment(reply, ip, tcp,
                                                  tcp_header, bytes, generation);
            goto tcp_received;
        }
        if ((flags & TCP_RST) && (flags & TCP_ACK) &&
            ack == sock->snd_nxt) {
            sock->reset = 1;
            sock->state = TCP_CLOSED;
        } else if ((flags & (TCP_SYN | TCP_ACK | TCP_RST)) ==
                   (TCP_SYN | TCP_ACK) && ack == sock->snd_nxt) {
            sock->snd_una = ack;
            sock->rto_retries = 0;
            if (sock->rtt_pending &&
                (int32_t)(ack - sock->rtt_seq) >= 0)
                tcp_rto_sample(sock, hpet_counter_now());
            sock->rcv_nxt = seq + 1;
            sock->sack_recent = sock->rcv_nxt;
            tcp_syn_options_t options = tcp_syn_options(tcp, tcp_header);
            sock->sack_permitted = options.sack_permitted;
            if (options.scale_present) {
                sock->send_window_scale = options.window_scale;
                sock->receive_window_scale = TCP_RECEIVE_SCALE;
            }
            sock->rcv_adv_right = sock->rcv_nxt +
                (sock->receive_window_scale ? TCP_RECEIVE_BYTES :
                                              TCP_UNSCALED_WINDOW);
            sock->remote_window = be16(tcp + 14);
            if (sock->max_window < sock->remote_window)
                sock->max_window = sock->remote_window;
            sock->snd_wl1 = seq;
            sock->snd_wl2 = ack;
            sock->remote_mss = options.mss;
            sock->cwnd = sock->syn_retransmitted ?
                         sock->remote_mss :
                         tcp_initial_cwnd(sock->remote_mss);
            sock->ssthresh = TCP_CWND_MAX;
            sock->state = TCP_ESTABLISHED;
            reply_bytes = tcp_sack_ack_frame(reply, sock);
        }
        goto tcp_received;
    }
    /* A reset must match the next byte expected from this peer. */
    if (flags & TCP_RST) {
        if (seq == sock->rcv_nxt) {
            sock->reset = 1;
            sock->state = TCP_CLOSED;
        } else if (tcp_sequence_acceptable(sock, seq, 0)) {
            /* RFC 5961: an in-window but non-exact reset needs a challenge
             * ACK so a restarted peer can send an exact follow-up reset. */
            reply_bytes = tcp_sack_ack_frame(reply, sock);
        }
        goto tcp_received;
    }
    if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
        ack == sock->snd_una && seq + 1 == sock->rcv_nxt) {
        /* Our final handshake ACK may have been lost. */
        reply_bytes = tcp_sack_ack_frame(reply, sock);
        goto tcp_received;
    }
    if (flags & TCP_SYN) {
        /* A SYN on an established tuple may be a peer restart. Challenge it
         * without destroying the old connection on one unauthenticated bit. */
        reply_bytes = tcp_sack_ack_frame(reply, sock);
        goto tcp_received;
    }
    size_t segment_bytes = bytes - tcp_header + ((flags & TCP_FIN) != 0);
    if (!tcp_sequence_acceptable(sock, seq, segment_bytes)) {
        reply_bytes = tcp_sack_ack_frame(reply, sock);
        goto tcp_received;
    }
    if (!(flags & TCP_ACK) || (flags & TCP_SYN)) goto tcp_received;
    if ((int32_t)(ack - sock->snd_nxt) > 0) {
        /* This ACK claims data that we have not sent. Its payload and
         * window advertisement are both invalid for this connection. */
        reply_bytes = tcp_sack_ack_frame(reply, sock);
        goto tcp_received;
    }
    if ((int32_t)(ack - sock->snd_una) >= 0 &&
        (int32_t)(sock->snd_nxt - ack) >= 0) {
        if (sock->sending)
            sock->tx.last_reply_at = hpet_counter_now();
        uint32_t previous = sock->snd_una;
        tcp_sack_update(sock, tcp, tcp_header, ack);
        if (sock->fast_recovery && sock->sack_permitted &&
            (int32_t)(sock->tx.sack_highest - ack) > 0)
            sock->sack_recovery_active = 1;
        uint32_t advertised_window =
            (uint32_t)be16(tcp + 14) << sock->send_window_scale;
        /* A window update, a data-bearing ACK, or an ACK with no flight is
         * not evidence of a lost segment. */
        bool duplicate = sock->sending && ack == previous &&
            sock->snd_nxt != previous && bytes == tcp_header &&
            !(flags & (TCP_SYN | TCP_FIN)) &&
            advertised_window != 0 &&
            advertised_window == sock->remote_window;
        if (duplicate && sock->remote_mss) {
            if (sock->duplicate_acks < 255) sock->duplicate_acks++;
            if (sock->duplicate_acks <= 2 && !sock->fast_recovery &&
                (int32_t)(previous - sock->recover_seq) > 0)
                sock->limited_transmit = sock->duplicate_acks;
        } else if (ack == previous) {
            sock->duplicate_acks = 0;
            sock->limited_transmit = 0;
        }
        uint32_t lost_first, lost_length;
        bool sack_loss = !sock->fast_recovery && sock->sack_permitted &&
            sock->sending &&
            ack == previous && sock->tx.sack_bitmap &&
            tcp_sack_find_lost(sock, &lost_first, &lost_length);
        if (!sock->fast_recovery && sock->remote_mss &&
            (int32_t)(previous - sock->recover_seq) > 0 &&
            ((duplicate && sock->duplicate_acks >= 3) || sack_loss)) {
            tcp_enter_fast_recovery(sock);
        } else if (duplicate && sock->fast_recovery &&
                   sock->cwnd < TCP_CWND_MAX) {
            sock->cwnd += sock->remote_mss;
            if (sock->cwnd > TCP_CWND_MAX)
                sock->cwnd = TCP_CWND_MAX;
        }
        sock->snd_una = ack;
        if (ack != previous) {
            if (sock->sending)
                sock->last_data_activity_at = hpet_counter_now();
            sock->duplicate_acks = 0;
            sock->limited_transmit = 0;
            sock->rto_retries = 0;
            if (sock->fast_recovery) {
                if ((int32_t)(ack - sock->recover_seq) >= 0) {
                    /* NewReno leaves recovery only after the flight that
                     * entered fast retransmit is cumulatively confirmed. */
                    uint32_t flight = sock->snd_nxt - ack;
                    uint32_t minimum = flight > sock->remote_mss ?
                                       flight : sock->remote_mss;
                    minimum += sock->remote_mss;
                    sock->cwnd = sock->ssthresh < minimum ?
                                 sock->ssthresh : minimum;
                    sock->fast_recovery = 0;
                    sock->sack_recovery_active = 0;
                    sock->sack_rescue_sent = 0;
                    sock->sack_rescue_after = 0;
                    sock->fast_retransmit_pending = 0;
                    sock->fast_retransmit_forced = 0;
                    sock->ca_acked = 0;
                } else {
                    uint32_t newly_acked = ack - previous;
                    uint32_t reduced = sock->cwnd > newly_acked ?
                                       sock->cwnd - newly_acked : 0;
                    if (newly_acked >= sock->remote_mss)
                        reduced += sock->remote_mss;
                    sock->cwnd = reduced > sock->remote_mss ?
                                 reduced : sock->remote_mss;
                    /* NewReno retransmits the next hole on every partial
                     * ACK. A SACK recovery uses the scoreboard and the
                     * one-time rescue rule instead. */
                    sock->fast_retransmit_pending =
                        !sock->sack_recovery_active;
                    sock->fast_retransmit_forced =
                        !sock->sack_recovery_active;
                }
            } else {
                tcp_cwnd_acked(sock, ack - previous);
            }
        }
        if (ack != previous && sock->rtt_pending &&
            (int32_t)(ack - sock->rtt_seq) >= 0)
            tcp_rto_sample(sock, hpet_counter_now());
        if ((int32_t)(seq - sock->snd_wl1) > 0 ||
            (seq == sock->snd_wl1 &&
             (int32_t)(ack - sock->snd_wl2) >= 0)) {
            sock->remote_window = advertised_window;
            if (sock->max_window < sock->remote_window)
                sock->max_window = sock->remote_window;
            sock->snd_wl1 = seq;
            sock->snd_wl2 = ack;
        }
        if (sock->state == TCP_FIN_WAIT && ack == sock->snd_nxt)
            sock->fin_acked = 1;
        if (sock->fast_recovery && sock->sack_permitted &&
            !sock->fast_retransmit_pending) {
            uint32_t first, length;
            if (tcp_sack_find_lost(sock, &first, &length))
                sock->fast_retransmit_pending = 1;
        }
    }
    if ((flags & TCP_URG) && be16(tcp + 18)) {
        uint32_t end = seq + be16(tcp + 18);
        if (!sock->rcv_up_valid || (int32_t)(end - sock->rcv_up) > 0) {
            sock->rcv_up = end;
            sock->rcv_up_valid = 1;
        }
    }
    size_t data_bytes = bytes - tcp_header;
    if (data_bytes || (flags & TCP_FIN)) {
        tcp_receive_data(sock, seq, tcp + tcp_header, data_bytes,
                         (flags & TCP_FIN) != 0);
        /* Duplicate/out-of-order data elicits the current ACK. */
        reply_bytes = tcp_sack_ack_frame(reply, sock);
    }
tcp_received:
    spin_unlock(&tcp_lock);
    if (reply_bytes)
        send_control_frame(reply, reply_bytes, generation);
    if (sock && tcp_event_ready)
        irq_event_signal(&tcp_event);
    if (sock) poll_notify();
}

static void send_icmp_error(const uint8_t *frame, size_t ip_header,
                            size_t ip_bytes, uint8_t type, uint8_t code,
                            const net_ipv4_config_t *config,
                            uint32_t generation)
{
    const uint8_t *incoming_ip = frame + 14;
    /* Never send an ICMP error about a link-layer broadcast or multicast. */
    if (!config->address || (frame[0] & 1)) return;
    uint64_t now = hpet_counter_now();
    spin_lock(&state_lock);
    bool allowed = iface_from_generation(generation) &&
        (!icmp_error_sent ||
         hpet_elapsed_ms(last_icmp_error, now) >= ICMP_ERROR_INTERVAL_MS);
    if (allowed) {
        last_icmp_error = now;
        icmp_error_sent = 1;
    }
    spin_unlock(&state_lock);
    if (!allowed) return;

    /* RFC 792 quotes the offending IP header and its first eight data
     * bytes, so a transport can identify the original destination port. */
    size_t quote = ip_bytes - ip_header;
    if (quote > 8) quote = 8;
    quote += ip_header;
    uint8_t reply[14 + 20 + 8 + 60 + 8] = {0};
    ethernet_header(reply, frame + 6, ETH_IPV4, generation);
    uint8_t *ip = reply + 14;
    ip[0] = 0x45;
    put16(ip + 2, 20 + 8 + quote);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = IP_ICMP;
    put32(ip + 12, config->address);
    put32(ip + 16, be32(incoming_ip + 12));
    put16(ip + 10, checksum(ip, 20));
    uint8_t *icmp = ip + 20;
    icmp[0] = type;
    icmp[1] = code;
    memcpy(icmp + 8, incoming_ip, quote);
    put16(icmp + 2, checksum(icmp, 8 + quote));
    send_control_frame(reply, 14 + 20 + 8 + quote, generation);
}

/* An ICMP error quotes the original IP header and at least eight payload
 * bytes. Match those bytes to a current operation before reporting it; an
 * unrelated or stale error must not interrupt another socket. */
static void receive_icmp_error(const uint8_t *icmp, size_t icmp_bytes,
                               const net_ipv4_config_t *config,
                               uint32_t generation)
{
    uint8_t type = icmp[0], code = icmp[1];
    if ((type != ICMP_DEST_UNREACHABLE &&
         type != ICMP_TIME_EXCEEDED &&
         type != ICMP_PARAMETER_PROBLEM) ||
        (type == ICMP_DEST_UNREACHABLE && code > 15) ||
        (type == ICMP_TIME_EXCEEDED && code > 1) ||
        (type == ICMP_PARAMETER_PROBLEM && code > 2) ||
        icmp_bytes < 8 + 20 + 8)
        return;
    const uint8_t *original = icmp + 8;
    size_t quoted = icmp_bytes - 8;
    size_t header = (original[0] & 15U) * 4U;
    if ((original[0] >> 4) != 4 || header < 20 ||
        header + 8 > quoted || be16(original + 2) < header + 8 ||
        (be16(original + 6) & 0x1fffU) ||
        checksum(original, header) != 0 ||
        be32(original + 12) != config->address)
        return;
    uint32_t destination = be32(original + 16);
    const uint8_t *transport = original + header;
    if (original[9] == IP_UDP) {
        uint16_t source_port = be16(transport);
        uint16_t destination_port = be16(transport + 2);
        uint16_t id = be16(original + 4);
        uint16_t reported_mtu =
            type == ICMP_DEST_UNREACHABLE &&
            code == ICMP_FRAGMENTATION_NEEDED ?
            be16(icmp + 6) : 0;
        uint16_t quoted_bytes = be16(original + 2);
        bool mtu_report = type == ICMP_DEST_UNREACHABLE &&
                          code == ICMP_FRAGMENTATION_NEEDED &&
                          (be16(original + 6) & 0x4000U) &&
                          quoted_bytes <= IPV4_INTERFACE_MTU;
        uint16_t reduced_mtu = reported_mtu ? reported_mtu :
                               ipv4_older_pmtu_step(quoted_bytes);
        mtu_report = mtu_report && quoted_bytes > 68 &&
                     reduced_mtu >= 68 && reduced_mtu < quoted_bytes;
        uint64_t now = hpet_counter_now();
        bool matched = false, notify_udp = false;
        spin_lock(&udp_lock);
        for (unsigned i = 0; i < UDP_SOCKETS_MAX && !matched; i++) {
            udp_socket_t *sock = udp_sockets[i];
            if (!sock || sock->port != source_port) continue;
            for (unsigned j = 0; j < UDP_SENT_HISTORY; j++) {
                udp_sent_t *sent = &sock->sent[j];
                if (!sent->valid || sent->generation != generation ||
                    sent->destination != destination ||
                    sent->destination_port != destination_port ||
                    sent->ip_id != id ||
                    hpet_elapsed_ms(sent->sent_at, now) > UDP_ICMP_MATCH_MS)
                    continue;
                matched = true;
                if (sent->reported && sent->reported_type == type &&
                    sent->reported_code == code &&
                    sent->reported_mtu == reported_mtu)
                    break;
                sent->reported = 1;
                sent->reported_type = type;
                sent->reported_code = code;
                sent->reported_mtu = reported_mtu;
                if (mtu_report)
                    udp_lower_path_mtu_locked(destination, generation,
                                              reduced_mtu, now);
                net_icmp_error_t error = {
                    .type = type,
                    .code = code,
                    .next_hop_mtu = reported_mtu,
                    .peer = {.ip = destination, .port = destination_port}
                };
                if (sock->error_count == UDP_ERROR_QUEUE_DEPTH) {
                    sock->error_head =
                        (sock->error_head + 1) % UDP_ERROR_QUEUE_DEPTH;
                    sock->error_count--;
                }
                sock->errors[(sock->error_head + sock->error_count) %
                             UDP_ERROR_QUEUE_DEPTH] = error;
                sock->error_count++;
                notify_udp = true;
                break;
            }
        }
        spin_unlock(&udp_lock);
        if (notify_udp && udp_event_ready) irq_event_signal(&udp_event);
        if (notify_udp) poll_notify();
    } else if (original[9] == IP_TCP) {
        uint16_t source_port = be16(transport);
        uint16_t destination_port = be16(transport + 2);
        uint32_t sequence = be32(transport + 4);
        bool matched_tcp = false;
        spin_lock(&tcp_lock);
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
            tcp_socket_t *entry = tcp_sockets[i];
            if (!entry) continue;
            for (unsigned j = 0;
                 j < (entry->state == TCP_LISTEN ? TCP_LISTEN_BACKLOG : 1);
                 j++) {
                tcp_socket_t *sock = entry->state == TCP_LISTEN ?
                    entry->pending[j] : entry;
                if (!sock || sock->state == TCP_CLOSED ||
                    sock->generation != generation ||
                    sock->local_ip != config->address ||
                    sock->remote_ip != destination ||
                    sock->local_port != source_port ||
                    sock->remote_port != destination_port ||
                    (uint32_t)(sequence - sock->snd_una) >=
                    (uint32_t)(sock->snd_nxt - sock->snd_una))
                    continue;
                matched_tcp = true;
                sock->last_error.type = type;
                sock->last_error.code = code;
                sock->last_error.next_hop_mtu =
                    type == ICMP_DEST_UNREACHABLE &&
                    code == ICMP_FRAGMENTATION_NEEDED ?
                    be16(icmp + 6) : 0;
                sock->last_error.peer.ip = destination;
                sock->last_error.peer.port = destination_port;
                sock->last_error.peer.reserved = 0;
                sock->error_valid = 1;
                if (type == ICMP_DEST_UNREACHABLE &&
                    code == ICMP_FRAGMENTATION_NEEDED) {
                    uint16_t mtu = sock->last_error.next_hop_mtu;
                    uint16_t quoted_bytes = be16(original + 2);
                    uint16_t current_mtu = 40U + sock->remote_mss;
                    if (sock->remote_mss && quoted_bytes > 68 &&
                        quoted_bytes <= current_mtu) {
                        if (!mtu)
                            mtu = ipv4_older_pmtu_step(quoted_bytes);
                        if (mtu >= 68 && mtu < quoted_bytes &&
                            mtu < current_mtu) {
                            uint16_t old_mss = sock->remote_mss;
                            sock->remote_mss = mtu - 40;
                            if (sock->cwnd) {
                                uint32_t adjusted = (uint64_t)sock->cwnd *
                                    sock->remote_mss / old_mss;
                                sock->cwnd = adjusted < sock->remote_mss ?
                                             sock->remote_mss : adjusted;
                            }
                        }
                    }
                } else if (type == ICMP_DEST_UNREACHABLE &&
                           (code == 2 || code == 3)) {
                    sock->icmp_hard = 1;
                    sock->state = TCP_CLOSED;
                }
                break;
            }
            if (matched_tcp) break;
        }
        spin_unlock(&tcp_lock);
        if (matched_tcp && tcp_event_ready)
            irq_event_signal(&tcp_event);
        if (matched_tcp) poll_notify();
    } else if (original[9] == IP_ICMP &&
               transport[0] == ICMP_ECHO_REQUEST &&
               be16(transport + 6) == 1) {
        spin_lock(&state_lock);
        if (echo.active && echo.generation == generation &&
            echo.destination == destination &&
            echo.identifier == be16(transport + 4))
            echo.error = 1;
        spin_unlock(&state_lock);
    }
}

static void receive_icmp_redirect(const uint8_t *icmp, size_t icmp_bytes,
                                  uint32_t source,
                                  const net_ipv4_config_t *config,
                                  uint32_t generation)
{
    if (icmp[1] > 3 || icmp_bytes < 8 + 20 + 8)
        return;
    const uint8_t *original = icmp + 8;
    size_t quoted = icmp_bytes - 8;
    size_t header = (original[0] & 15U) * 4U;
    if ((original[0] >> 4) != 4 || header < 20 ||
        header + 8 > quoted || be16(original + 2) < header + 8 ||
        (be16(original + 6) & 0x1fffU) ||
        checksum(original, header) != 0 ||
        be32(original + 12) != config->address)
        return;
    uint32_t destination = be32(original + 16);
    uint32_t gateway = be32(icmp + 4);
    if (!unicast_ip(destination) || destination == config->address ||
        (destination & config->netmask) ==
            (config->address & config->netmask) ||
        !on_link(config, gateway))
        return;
    route_choice_t base;
    if (route_lookup(destination, config->address, generation >> 24,
                     &base) || base.generation != generation ||
        !base.route.gateway) return;

    uint64_t now = hpet_counter_now();
    spin_lock(&state_lock);
    if (!iface_from_generation(generation)) {
        spin_unlock(&state_lock);
        return;
    }
    redirect_route_t *route = redirect_find(destination, generation, now);
    uint32_t first_hop = route ? route->gateway : base.route.gateway;
    if (source != first_hop) {
        spin_unlock(&state_lock);
        return;
    }
    uint8_t known_mac[6];
    bool request_arp = gateway != first_hop &&
                       !arp_lookup(gateway, known_mac, now, generation) &&
                       arp_request_due(gateway, now, generation);
    if (!route) {
        route = &redirect_routes[0];
        for (unsigned i = 0; i < REDIRECT_ROUTES; i++) {
            redirect_route_t *candidate = &redirect_routes[i];
            if (!candidate->destination ||
                candidate->generation != generation ||
                hpet_elapsed_ms(candidate->learned_at, now) >=
                    REDIRECT_LIFETIME_MS) {
                route = candidate;
                break;
            }
            if (hpet_elapsed_ms(candidate->learned_at, now) >
                hpet_elapsed_ms(route->learned_at, now))
                route = candidate;
        }
    }
    *route = (redirect_route_t){
        .destination = destination, .gateway = gateway,
        .generation = generation, .learned_at = now
    };
    spin_unlock(&state_lock);
    if (request_arp) {
        static const uint8_t broadcast[6] = {255,255,255,255,255,255};
        send_arp(1, broadcast, gateway, NULL, config, generation, true);
    }
}

static void report_fragment_timeout(const uint8_t *first_fragment,
                                     size_t quoted_ip_bytes,
                                     uint32_t generation)
{
    uint32_t current_generation;
    const uint8_t *ip = first_fragment + 14;
    net_ipv4_config_t config = config_snapshot_if(
        generation >> 24, be32(ip + 16), &current_generation);
    if (current_generation == generation &&
        config.address == be32(ip + 16))
        send_icmp_error(first_fragment, (ip[0] & 15U) * 4U,
                        quoted_ip_bytes, ICMP_TIME_EXCEEDED,
                        ICMP_REASSEMBLY_TIMEOUT, &config, generation);
}

/* The generic IPv4 option format has one-byte EOL/NOP entries and otherwise
 * a length that includes its type and length bytes. Ignore unknown options,
 * but never pass a malformed option list to a transport or reassembly slot.
 * Source routes require forwarding or a reverse route in replies. Until that
 * path exists, reject them instead of delivering to a transport as ordinary
 * local traffic. */
static bool accept_ipv4_options(const uint8_t *ip, size_t header_bytes)
{
    for (size_t at = 20; at < header_bytes;) {
        uint8_t kind = ip[at];
        if (kind == 0) return true;
        if (kind == 1) { at++; continue; }
        if (header_bytes - at < 2) return false;
        uint8_t option_bytes = ip[at + 1];
        if (option_bytes < 2 || option_bytes > header_bytes - at)
            return false;
        if (kind == IP_OPTION_LSRR || kind == IP_OPTION_SSRR)
            return false;
        at += option_bytes;
    }
    return true;
}

static void receive_ipv4(net_device_t *device, const uint8_t *frame,
                         size_t length)
{
    if (length < 14 + 20)
        return;
    const uint8_t *ip = frame + 14;
    uint8_t header_bytes = (ip[0] & 15) * 4;
    if ((ip[0] >> 4) != 4 || header_bytes < 20 ||
        length < 14U + header_bytes || checksum(ip, header_bytes) != 0 ||
        !accept_ipv4_options(ip, header_bytes))
        return;
    uint16_t total = be16(ip + 2);
    uint32_t source = be32(ip + 12);
    uint32_t destination = be32(ip + 16);
    uint32_t generation;
    net_ipv4_config_t config =
        config_snapshot_if(device->ifindex, destination, &generation);
    /* A peer on our subnet cannot use its network/broadcast address or
     * impersonate our own address as an IPv4 source. Reject before storing
     * fragments or delivering anything to a transport socket. */
    if (config.address &&
        (source & config.netmask) == (config.address & config.netmask) &&
        !on_link(&config, source))
        return;
    uint16_t fragment = be16(ip + 6);
    if (total < header_bytes || total > length - 14 || !ip[8] ||
        (fragment & 0x8000) ||
        ((fragment & 0x4000) && (fragment & 0x3fff)) ||
        !unicast_ip(source))
        return;
    if (!firewall_allow_ingress(device->ifindex, ip, total)) return;
    if (fragment & 0x3fff) {
        bool local = config.address && destination == config.address;
        bool possible_udp = ip[9] == IP_UDP &&
            (local_broadcast(&config, destination) ||
             (!config.address && unicast_ip(destination)));
        if (!local && !possible_udp) return;
        ipv4_reassembled_t complete;
        if (ipv4_frag_push(frame, length, generation, &complete)) {
            receive_ipv4(device, complete.frame, complete.length);
            ipv4_frag_release(complete.slot);
        }
        return;
    }
    bool dhcp_reply = ip[9] == IP_UDP &&
                      total - header_bytes >= 8 &&
                      be16(ip + header_bytes + 2) == 68;
    bool udp_broadcast = ip[9] == IP_UDP &&
                         (config.address || dhcp_reply) &&
                         local_broadcast(&config, destination);
    bool preconfigured_dhcp = !config.address && dhcp_reply &&
                              unicast_ip(destination);
    if ((!config.address || destination != config.address) &&
        !udp_broadcast && !preconfigured_dhcp)
        return;
    if (ip[9] == IP_UDP) {
        if (receive_udp(ip, header_bytes, total, udp_broadcast,
                        device->ifindex, generation) ==
                UDP_DELIVERY_UNBOUND &&
            destination == config.address)
            send_icmp_error(frame, header_bytes, total,
                            ICMP_DEST_UNREACHABLE,
                            ICMP_PORT_UNREACHABLE, &config, generation);
        return;
    }
    if (ip[9] == IP_TCP) {
        receive_tcp(ip, header_bytes, total, generation);
        return;
    }
    if (ip[9] != IP_ICMP) {
        send_icmp_error(frame, header_bytes, total,
                        ICMP_DEST_UNREACHABLE,
                        ICMP_PROTOCOL_UNREACHABLE, &config, generation);
        return;
    }
    const uint8_t *icmp = ip + header_bytes;
    size_t icmp_bytes = total - header_bytes;
    if (icmp_bytes < 8 || checksum(icmp, icmp_bytes) != 0)
        return;
    if (icmp[0] == ICMP_DEST_UNREACHABLE ||
        icmp[0] == ICMP_TIME_EXCEEDED ||
        icmp[0] == ICMP_PARAMETER_PROBLEM) {
        receive_icmp_error(icmp, icmp_bytes, &config, generation);
        return;
    }
    if (icmp[0] == ICMP_REDIRECT) {
        receive_icmp_redirect(icmp, icmp_bytes, source, &config, generation);
        return;
    }
    if (icmp[1] != 0) return;
    if (icmp[0] == ICMP_ECHO_REPLY) {
        spin_lock(&state_lock);
        if (echo.active && echo.generation == generation &&
            icmp_bytes == 16 &&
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
    ethernet_header(reply, frame + 6, ETH_IPV4, generation);
    uint8_t *out_ip = reply + 14;
    memset(out_ip, 0, 20);
    out_ip[0] = 0x45;
    put16(out_ip + 2, 20 + icmp_bytes);
    put16(out_ip + 6, 0x4000); /* Do not fragment. */
    out_ip[8] = 64;
    out_ip[9] = IP_ICMP;
    put32(out_ip + 12, config.address);
    put32(out_ip + 16, source);
    put16(out_ip + 10, checksum(out_ip, 20));
    uint8_t *out_icmp = out_ip + 20;
    memcpy(out_icmp, icmp, icmp_bytes);
    out_icmp[0] = ICMP_ECHO_REPLY;
    put16(out_icmp + 2, 0);
    put16(out_icmp + 2, checksum(out_icmp, icmp_bytes));
    if (generation_valid(generation))
        send_control_frame(reply, reply_bytes, generation);
}

static int udp_release(inode_t *inode, file_t *file)
{
    (void)inode;
    udp_socket_t *sock = file->private_data;
    udp_datagram_t *discarded[UDP_QUEUE_DEPTH];
    unsigned discarded_count = 0;
    spin_lock(&udp_lock);
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++)
        if (udp_sockets[i] == sock) udp_sockets[i] = NULL;
    for (unsigned i = 0; i < sock->count; i++) {
        unsigned slot = (sock->head + i) % UDP_QUEUE_DEPTH;
        discarded[discarded_count++] = sock->queue[slot];
        sock->queue[slot] = NULL;
    }
    sock->head = sock->count = 0;
    spin_unlock(&udp_lock);
    for (unsigned i = 0; i < discarded_count; i++)
        if (atomic_dec_and_test(&discarded[i]->refs))
            kfree(discarded[i]);
    kfree(sock);
    return 0;
}

static unsigned udp_poll(struct file *file)
{
    udp_socket_t *sock = file->private_data;
    unsigned ready = OS_POLLOUT;
    spin_lock(&udp_lock);
    if (sock->count) ready |= OS_POLLIN;
    if (sock->error_count) ready |= OS_POLLERR;
    spin_unlock(&udp_lock);
    return ready;
}

static file_operations_t udp_file_ops = {
    .release = udp_release, .poll = udp_poll
};

static udp_socket_t *udp_fd_socket(int fd)
{
    pcb_t *task = get_current();
    if (fd < 0 || fd >= NR_OPEN_DEFAULT) return NULL;
    file_t *file = task->fds[fd].file;
    if (!file) return NULL;
    if (file->file_ops == &udp_file_ops) return file->private_data;
    if (file->file_ops == &posix_socket_ops) {
        posix_socket_t *socket = file->private_data;
        return socket->type == OS_SOCK_DGRAM ? socket->native : NULL;
    }
    return NULL;
}

int net_udp_open_bound(uint16_t port, uint32_t flags,
                       uint32_t ifindex, uint32_t local_address)
{
    if ((flags & ~UDP_OPEN_REUSE) || (!port && flags))
        return OS_ERR_INVALID;
    if (!active_device) return OS_ERR_UNAVAILABLE;
    if ((ifindex && ifindex > device_count) ||
        (local_address && (!ifindex ||
                           !address_owned(ifindex, local_address))))
        return OS_ERR_INVALID;
    pcb_t *task = get_current();
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->fds[i].file) { fd = i; break; }
    if (fd < 0) return OS_ERR_TOO_MANY_FILES;
    file_t *file = kmalloc(sizeof(*file));
    udp_socket_t *sock = kmalloc(sizeof(*sock));
    if (!file || !sock) {
        if (file) kfree(file);
        if (sock) kfree(sock);
        return OS_ERR_NO_MEMORY;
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
    bool conflict = !port;
    for (unsigned i = 0; i < UDP_SOCKETS_MAX; i++) {
        udp_socket_t *other = udp_sockets[i];
        if (!other || other->port != port) continue;
        bool overlaps = (!ifindex || !other->bound_ifindex ||
                         ifindex == other->bound_ifindex) &&
                        (!local_address || !other->bound_address ||
                         local_address == other->bound_address);
        if (overlaps && (!(flags & UDP_OPEN_REUSE) || !other->reuse))
            conflict = true;
    }
    if (slot < 0 || conflict) {
        spin_unlock(&udp_lock);
        kfree(sock);
        kfree(file);
        return slot < 0 ? OS_ERR_TOO_MANY_FILES : OS_ERR_ADDR_IN_USE;
    }
    sock->port = port;
    sock->reuse = (flags & UDP_OPEN_REUSE) != 0;
    sock->bound_ifindex = ifindex;
    sock->bound_address = local_address;
    udp_sockets[slot] = sock;
    spin_unlock(&udp_lock);
    file->file_ops = &udp_file_ops;
    file->private_data = sock;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->fds[fd].file = file;
    task->fds[fd].flags = 0;
    return fd;
}

int net_udp_open_ex(uint16_t port, uint32_t flags)
{
    return net_udp_open_bound(port, flags, 0, 0);
}

int net_udp_open(uint16_t port)
{
    return net_udp_open_ex(port, 0);
}

static int resolve_mac(uint32_t destination, uint8_t mac[6],
                       const net_ipv4_config_t *config,
                       uint32_t generation, uint64_t call_started,
                       uint32_t timeout_ms)
{
    net_device_t *device = device_from_generation(generation);
    if (!device || !device->link_up(device->context))
        return OS_ERR_UNAVAILABLE;
    if (!on_link(config, destination)) return OS_ERR_NET_UNREACH;
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        uint64_t now = hpet_counter_now();
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(call_started, now) >= timeout_ms)
            return NET_ERR_TIMEOUT;
        spin_lock(&state_lock);
        bool found = iface_from_generation(generation) &&
                     arp_lookup(destination, mac, now, generation);
        bool changed = !iface_from_generation(generation);
        bool request = !found && !changed &&
                       arp_request_due(destination, now, generation);
        spin_unlock(&state_lock);
        if (changed) return OS_ERR_UNAVAILABLE;
        if (found) return 0;
        if (request) {
            int result = send_arp(1, broadcast, destination, NULL, config,
                                  generation, false);
            if (result < 0) return result;
        }
        uint64_t started = hpet_counter_now();
        while (hpet_elapsed_ms(started, hpet_counter_now()) <
               ARP_REQUEST_INTERVAL_MS) {
            uint64_t current = hpet_counter_now();
            if (timeout_ms != NET_TIMEOUT_INFINITE &&
                hpet_elapsed_ms(call_started, current) >= timeout_ms)
                return NET_ERR_TIMEOUT;
            spin_lock(&state_lock);
            found = iface_from_generation(generation) &&
                    arp_lookup(destination, mac, current, generation);
            changed = !iface_from_generation(generation);
            spin_unlock(&state_lock);
            if (changed || !device->link_up(device->context))
                return OS_ERR_UNAVAILABLE;
            if (found) return 0;
            sys_yield();
        }
    }
    if (timeout_ms != NET_TIMEOUT_INFINITE &&
        hpet_elapsed_ms(call_started, hpet_counter_now()) >= timeout_ms)
        return NET_ERR_TIMEOUT;
    spin_lock(&state_lock);
    bool found = iface_from_generation(generation) &&
                 arp_lookup(destination, mac, hpet_counter_now(), generation);
    spin_unlock(&state_lock);
    return found ? 0 : OS_ERR_TIMEOUT;
}

static int udp_sendto_peer(int fd, udp_peer_t peer,
                           const void *user_data, size_t length,
                           uint32_t timeout_ms)
{
    udp_socket_t *sock = udp_fd_socket(fd);
    pcb_t *task = get_current();
    if (!sock) return OS_ERR_BAD_FD;
    if (length > UDP_SEND_MAX) return OS_ERR_TOO_LARGE;
    if (!user_buffer_accessible(task->cr3, user_data, length, false))
        return OS_ERR_BAD_ADDRESS;
    uint32_t generation = 0, hop = 0;
    net_ipv4_config_t config = {0};
    bool dhcp_broadcast = sock->port == 68 && peer.port == 67 &&
                          peer.ip == 0xffffffffU;
    bool broadcast = peer.ip == 0xffffffffU;
    if (peer.reserved &&
        (!dhcp_broadcast || peer.reserved != UDP_SEND_SOURCE_ZERO))
        return OS_ERR_INVALID;
    if (!peer.port) return OS_ERR_INVALID;
    if (broadcast) {
        uint32_t ifindex = sock->bound_ifindex ? sock->bound_ifindex :
                           device_count == 1 ? 1 : 0;
        if (!ifindex) return OS_ERR_INVALID;
        config = config_snapshot_if(ifindex, sock->bound_address,
                                    &generation);
        if (sock->bound_address && config.address != sock->bound_address)
            return OS_ERR_UNAVAILABLE;
    } else {
        route_choice_t route;
        if (route_lookup(peer.ip, sock->bound_address,
                         sock->bound_ifindex, &route))
            return OS_ERR_NET_UNREACH;
        config = route.source;
        generation = route.generation;
        hop = route.route.next_hop;
        broadcast = local_broadcast(&config, peer.ip);
    }
    if (broadcast && !config.address && !dhcp_broadcast)
        return OS_ERR_UNAVAILABLE;
    /* INIT uses 0.0.0.0, but REBINDING broadcasts from the leased address. */
    uint32_t source_ip = dhcp_broadcast && peer.reserved ? 0 : config.address;
    size_t udp_length = 8 + length;
    uint8_t *udp = kmalloc(udp_length);
    if (!udp) return OS_ERR_NO_MEMORY;
    spin_lock(&state_lock);
    uint16_t ip_id = next_identifier++;
    spin_unlock(&state_lock);
    put16(udp, sock->port);
    put16(udp + 2, peer.port);
    put16(udp + 4, udp_length);
    put16(udp + 6, 0);
    memcpy(udp + 8, user_data, length);
    uint16_t check = udp_checksum(source_ip, peer.ip, udp, udp_length);
    put16(udp + 6, check ? check : 0xffff);
    uint8_t mac[6];
    if (broadcast)
        memset(mac, 0xff, sizeof(mac));
    else {
        int result = resolve_mac(hop, mac, &config, generation,
                                 hpet_counter_now(), timeout_ms);
        if (result) {
            kfree(udp);
            return result;
        }
    }
    if (!generation_valid(generation)) {
        kfree(udp);
        return OS_ERR_UNAVAILABLE;
    }
    spin_lock(&udp_lock);
    uint16_t path_mtu = broadcast ? IPV4_INTERFACE_MTU :
        udp_path_mtu_locked(peer.ip, generation, hpet_counter_now());
    unsigned sent_slot = sock->sent_next;
    sock->sent_next = (sock->sent_next + 1) % UDP_SENT_HISTORY;
    sock->sent[sent_slot] = (udp_sent_t){
        .destination = peer.ip,
        .generation = generation,
        .destination_port = peer.port,
        .ip_id = ip_id,
        .sent_at = hpet_counter_now(),
        .valid = 1
    };
    spin_unlock(&udp_lock);
    /* A previously reported path MTU limits each emitted IPv4 packet.
     * Keep existing datagram semantics: a larger UDP datagram is fragmented,
     * while one that fits is sent with DF so a new decrease is reported. */
    bool fragmented = udp_length + 20U > path_mtu;
    size_t fragment_bytes = fragmented ?
        (((size_t)path_mtu - 20U) & ~7U) : udp_length;
    int failed = 0;
    for (size_t offset = 0; offset < udp_length;
         offset += fragment_bytes) {
        size_t piece = udp_length - offset;
        if (piece > fragment_bytes) piece = fragment_bytes;
        uint8_t frame[NET_ETH_FRAME_MAX] = {0};
        uint8_t *ip = frame + 14;
        ethernet_header(frame, mac, ETH_IPV4, generation);
        ip[0] = 0x45;
        put16(ip + 2, 20 + piece);
        put16(ip + 4, ip_id);
        put16(ip + 6, (fragmented ?
                        ((offset + piece < udp_length ? 0x2000 : 0) |
                         (offset / 8)) : 0x4000));
        ip[8] = 64;
        ip[9] = IP_UDP;
        put32(ip + 12, source_ip);
        put32(ip + 16, peer.ip);
        put16(ip + 10, checksum(ip, 20));
        memcpy(ip + 20, udp + offset, piece);
        failed = send_data_frame(frame, 14 + 20 + piece, generation);
        if (failed < 0) {
            break;
        }
    }
    kfree(udp);
    if (failed < 0) {
        spin_lock(&udp_lock);
        if (sock->sent[sent_slot].ip_id == ip_id &&
            sock->sent[sent_slot].generation == generation)
            sock->sent[sent_slot].valid = 0;
        spin_unlock(&udp_lock);
        return failed;
    }
    return (int)length;
}

int net_udp_sendto(int fd, const udp_peer_t *user_peer,
                   const void *user_data, size_t length)
{
    if (!user_buffer_accessible(get_current()->cr3, user_peer,
                                sizeof(*user_peer), false))
        return OS_ERR_BAD_ADDRESS;
    return udp_sendto_peer(fd, *user_peer, user_data, length,
                           NET_TIMEOUT_INFINITE);
}

int net_udp_path_mtu(uint32_t destination)
{
    if (!active_device) return OS_ERR_UNAVAILABLE;
    if (!unicast_ip(destination)) return OS_ERR_INVALID;
    route_choice_t route;
    if (route_lookup(destination, 0, 0, &route))
        return OS_ERR_NET_UNREACH;
    spin_lock(&udp_lock);
    uint16_t mtu = udp_path_mtu_locked(destination, route.generation,
                                       hpet_counter_now());
    spin_unlock(&udp_lock);
    return mtu;
}

static int udp_recvfrom_peer(int fd, udp_peer_t *peer_out, void *data,
                             size_t capacity, uint32_t timeout_ms,
                             bool user_data)
{
    udp_socket_t *sock = udp_fd_socket(fd);
    pcb_t *task = get_current();
    if (!sock) return OS_ERR_BAD_FD;
    if (capacity > UDP_RECV_MAX) return OS_ERR_TOO_LARGE;
    if (user_data && !user_buffer_accessible(task->cr3, data, capacity, true))
        return OS_ERR_BAD_ADDRESS;
    uint64_t started = hpet_counter_now();
    uint64_t deadline_ns = timeout_ms == NET_TIMEOUT_INFINITE ? UINT64_MAX :
                           hpet_time_ns() + (uint64_t)timeout_ms * 1000000ULL;
    /* Sample before checking the queue: a packet arriving before sleep
     * changes the sequence and prevents a lost wakeup. */
    uint64_t seen = udp_event_ready ? irq_event_sequence(&udp_event) : 0;
    for (;;) {
        udp_datagram_t *packet = NULL;
        bool icmp_error = false;
        spin_lock(&udp_lock);
        if (sock->count) {
            packet = sock->queue[sock->head];
            sock->queue[sock->head] = NULL;
            sock->head = (sock->head + 1) % UDP_QUEUE_DEPTH;
            sock->count--;
        } else if (sock->error_count) {
            sock->last_error = sock->errors[sock->error_head];
            sock->error_head =
                (sock->error_head + 1) % UDP_ERROR_QUEUE_DEPTH;
            sock->error_count--;
            sock->error_valid = 1;
            icmp_error = true;
        }
        spin_unlock(&udp_lock);
        if (packet) {
            if (!generation_valid(packet->generation)) {
                if (atomic_dec_and_test(&packet->refs)) kfree(packet);
                continue;
            }
            int received = packet->length;
            if ((size_t)received > capacity) {
                /* The data is discarded, but callers still need the peer
                 * to decide whether this was their expected datagram. */
                *peer_out = packet->source;
                if (atomic_dec_and_test(&packet->refs)) kfree(packet);
                return NET_UDP_ERR_TRUNCATED;
            }
            int copied = user_data ?
                copy_to_user(data, packet->data, received) :
                (memcpy(data, packet->data, received), 0);
            *peer_out = packet->source;
            if (atomic_dec_and_test(&packet->refs)) kfree(packet);
            return copied < 0 ? copied : received;
        }
        if (icmp_error) return NET_ERR_ICMP;
        if (signal_pending_unblocked(get_current()))
            return NET_ERR_INTERRUPTED;
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms)
            return NET_ERR_TIMEOUT;
        if (udp_event_ready) {
            wait_result_t wr = irq_event_wait_until(&udp_event, &seen,
                                                    deadline_ns);
            if (wr == WAIT_TIMEOUT)
                return NET_ERR_TIMEOUT;
            if (wr == WAIT_INTERRUPTED)
                return NET_ERR_INTERRUPTED;
        } else {
            sys_yield();
        }
    }
}

int net_udp_recvfrom(int fd, udp_peer_t *user_peer, void *user_data,
                     size_t capacity, uint32_t timeout_ms)
{
    if (!user_buffer_accessible(get_current()->cr3, user_peer,
                                sizeof(*user_peer), true))
        return OS_ERR_BAD_ADDRESS;
    udp_peer_t peer;
    int result = udp_recvfrom_peer(fd, &peer, user_data, capacity,
                                   timeout_ms, true);
    if (result >= 0 || result == NET_UDP_ERR_TRUNCATED) {
        int copied = copy_to_user(user_peer, &peer, sizeof(peer));
        if (copied < 0) return copied;
    }
    return result;
}

static file_operations_t tcp_file_ops;

/* Sample the sequence before checking a socket's state. A packet arriving
 * between that check and sleep then changes the sequence, so no wake is lost. */
static void tcp_wait_for_change(uint64_t *seen)
{
    if (tcp_event_ready)
        irq_event_wait(&tcp_event, seen);
    else
        sys_yield();
}

static wait_result_t tcp_wait_for_change_until(uint64_t *seen,
                                               uint64_t started,
                                               uint32_t timeout_ms)
{
    if (!tcp_event_ready) {
        sys_yield();
        return WAIT_EVENT;
    }
    if (timeout_ms == NET_TIMEOUT_INFINITE)
        return irq_event_wait_until(&tcp_event, seen, UINT64_MAX);
    uint64_t elapsed_ms = hpet_elapsed_ms(started, hpet_counter_now());
    if (elapsed_ms >= timeout_ms)
        return WAIT_TIMEOUT;
    uint64_t deadline_ns = hpet_time_ns() +
                           (uint64_t)(timeout_ms - elapsed_ms) * 1000000ULL;
    return irq_event_wait_until(&tcp_event, seen, deadline_ns);
}

static tcp_socket_t *tcp_fd_socket(int fd)
{
    pcb_t *task = get_current();
    if (fd < 0 || fd >= NR_OPEN_DEFAULT) return NULL;
    file_t *file = task->fds[fd].file;
    if (!file) return NULL;
    if (file->file_ops == &tcp_file_ops) return file->private_data;
    if (file->file_ops == &posix_socket_ops) {
        posix_socket_t *socket = file->private_data;
        return socket->type == OS_SOCK_STREAM ? socket->native : NULL;
    }
    return NULL;
}

static int tcp_release(inode_t *inode, file_t *file)
{
    (void)inode;
    tcp_socket_t *sock = file->private_data;
    uint8_t frame[14 + 20 + 20];
    size_t bytes = 0;
    tcp_socket_t *pending[TCP_LISTEN_BACKLOG] = {0};
    uint8_t pending_frames[TCP_LISTEN_BACKLOG][14 + 20 + 20];
    size_t pending_bytes[TCP_LISTEN_BACKLOG] = {0};
    uint8_t *tx_data = NULL;
    bool current_generation = generation_valid(sock->generation);
    spin_lock(&tcp_lock);
    bool unread = tcp_unread_data(sock);
    bool compact = sock->graceful_close && sock->active_closer &&
        sock->fin_acked &&
        !sock->peer_fin && !unread && sock->state == TCP_FIN_WAIT &&
        current_generation;
    /* Drop the large receive ring and keep only what a late peer FIN needs. */
    if (compact) tcp_fin_wait2_store(sock);
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
        if (tcp_sockets[i] == sock) tcp_sockets[i] = NULL;
    if (sock->active_closer && sock->fin_acked && sock->peer_fin && !unread &&
        current_generation)
        tcp_time_wait_store(sock);
    if (sock->state == TCP_LISTEN) {
        for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++) {
            pending[i] = sock->pending[i];
            sock->pending[i] = NULL;
            if (pending[i] &&
                (pending[i]->state == TCP_SYN_RECEIVED ||
                 pending[i]->state == TCP_ESTABLISHED ||
                 pending[i]->state == TCP_CLOSE_WAIT))
                pending_bytes[i] = tcp_frame(pending_frames[i], pending[i],
                    pending[i]->snd_nxt, TCP_RST | TCP_ACK, NULL, 0);
        }
    } else if (!compact && current_generation &&
        (unread || !(sock->fin_acked && sock->peer_fin)) &&
        (sock->state != TCP_CLOSED ||
         (sock->rcv_nxt && !sock->reset)))
        bytes = tcp_frame(frame, sock, sock->snd_nxt,
                          TCP_RST | TCP_ACK, NULL, 0);
    sock->releasing = 1;
    sock->state = TCP_CLOSED;
    spin_unlock(&tcp_lock);
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    for (;;) {
        spin_lock(&tcp_lock);
        bool busy = sock->tx_busy || sock->sending == 1;
        if (!busy) {
            tx_data = sock->tx.data;
            sock->tx.data = NULL;
            sock->tx.sack_bitmap = NULL;
            sock->tx.retransmit_bitmap = NULL;
            sock->sending = 0;
        }
        spin_unlock(&tcp_lock);
        if (!busy) break;
        tcp_wait_for_change(&seen);
    }
    if (bytes) send_control_frame(frame, bytes, sock->generation);
    for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++)
        if (pending_bytes[i])
            send_control_frame(pending_frames[i], pending_bytes[i],
                               pending[i]->generation);
    if (tx_data) kfree(tx_data);
    for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++)
        if (pending[i]) kfree(pending[i]);
    kfree(sock);
    return 0;
}

static unsigned tcp_poll(struct file *file)
{
    tcp_socket_t *sock = file->private_data;
    unsigned ready = 0;
    spin_lock(&tcp_lock);
    if (sock->state == TCP_LISTEN) {
        for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++)
            if (sock->pending[i] &&
                (sock->pending[i]->state == TCP_ESTABLISHED ||
                 sock->pending[i]->state == TCP_CLOSE_WAIT)) {
                ready |= OS_POLLIN;
                break;
            }
    } else {
        if (sock->rx_count || sock->peer_fin || sock->posix_read_closed ||
            sock->state == TCP_CLOSED)
            ready |= OS_POLLIN;
        if ((sock->state == TCP_ESTABLISHED ||
             sock->state == TCP_CLOSE_WAIT) &&
            (!sock->sending ||
             (sock->sending == 2 && !sock->tx_busy &&
              sock->tx.length < TCP_TX_BUFFER_BYTES)))
            ready |= OS_POLLOUT;
        if (sock->state == TCP_CLOSED) {
            ready |= OS_POLLHUP;
            if (sock->reset || sock->icmp_hard || sock->failure_reason)
                ready |= OS_POLLERR;
        }
    }
    spin_unlock(&tcp_lock);
    return ready;
}

static int socket_file_fd(file_t *file);
static int socket_recvfrom_buffer(int fd, void *data, size_t size, int flags,
                                  os_sockaddr_in_t *address, uint32_t *length,
                                  bool user_data);

static ssize_t tcp_file_read(file_t *file, char *buf, size_t len,
                             UNUSED int64_t *pos)
{
    return socket_recvfrom_buffer(socket_file_fd(file), buf, len, 0,
                                  NULL, NULL, false);
}

static ssize_t tcp_file_write(file_t *file, const char *buf, size_t len,
                              UNUSED int64_t *pos)
{
    return net_socket_sendto(socket_file_fd(file), buf, len, 0, NULL, 0);
}

static file_operations_t tcp_file_ops = {
    .release = tcp_release, .poll = tcp_poll,
    .read = tcp_file_read, .write = tcp_file_write,
};

/* Only classify a closed socket when the receive or transmit path recorded
 * a cause. An ordinary local close has no failure reason to invent. */
static int tcp_closed_error(const tcp_socket_t *sock)
{
    if (sock->icmp_hard) return OS_ERR_ICMP;
    if (sock->reset) return OS_ERR_CONN_RESET;
    if (sock->failure_reason == NET_TCP_FAIL_TIMEOUT) return OS_ERR_TIMEOUT;
    if (sock->failure_reason == NET_TCP_FAIL_LOCAL) return OS_ERR_IO;
    return OS_ERR_UNCLASSIFIED;
}

static int tcp_listen_bound_impl(uint16_t port, uint32_t local_address,
                                 posix_socket_t *owner)
{
    if (!port) return OS_ERR_INVALID;
    if (!active_device) return OS_ERR_UNAVAILABLE;
    uint32_t generation = 0;
    if (local_address) {
        bool found = false;
        for (unsigned i = 1; i <= device_count; i++)
            if (address_owned(i, local_address)) {
                generation = ifaces[i - 1].generation;
                found = true;
                break;
            }
        if (!found) return OS_ERR_INVALID;
    }
    pcb_t *task = get_current();
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->fds[i].file) { fd = i; break; }
    if (fd < 0) return OS_ERR_TOO_MANY_FILES;
    /* A listener reserves sixteen full receive buffers. Reject the common
     * duplicate-port/full-table cases before allocating about 2.4 MiB.
     * The registration check below still resolves concurrent listeners. */
    spin_lock(&tcp_lock);
    bool available = false, already_bound = false;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        if (!tcp_sockets[i]) available = true;
        else if (tcp_sockets[i]->state == TCP_LISTEN &&
                 tcp_sockets[i]->local_port == port &&
                 (!local_address || !tcp_sockets[i]->local_ip ||
                  tcp_sockets[i]->local_ip == local_address))
            already_bound = true;
    }
    if (tcp_bound_conflict(port, local_address, owner))
        already_bound = true;
    spin_unlock(&tcp_lock);
    if (!available || already_bound)
        return already_bound ? OS_ERR_ADDR_IN_USE : OS_ERR_TOO_MANY_FILES;
    file_t *file = kmalloc(sizeof(*file));
    tcp_socket_t *listener = kmalloc(sizeof(*listener));
    if (!file || !listener) {
        if (file) kfree(file);
        if (listener) kfree(listener);
        return OS_ERR_NO_MEMORY;
    }
    memset(file, 0, sizeof(*file));
    memset(listener, 0, sizeof(*listener));
    for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++) {
        listener->pending[i] = kmalloc(sizeof(tcp_socket_t));
        if (!listener->pending[i]) {
            for (unsigned j = 0; j < i; j++) kfree(listener->pending[j]);
            kfree(listener);
            kfree(file);
            return OS_ERR_NO_MEMORY;
        }
        memset(listener->pending[i], 0, sizeof(tcp_socket_t));
        listener->pending[i]->state = TCP_CLOSED;
    }
    listener->local_ip = local_address;
    listener->local_port = port;
    listener->generation = generation;
    listener->state = TCP_LISTEN;
    spin_lock(&tcp_lock);
    int slot = -1;
    bool occupied = false;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        if (!tcp_sockets[i] && slot < 0) slot = i;
        if (tcp_sockets[i] && tcp_sockets[i]->state == TCP_LISTEN &&
            tcp_sockets[i]->local_port == port &&
            (!local_address || !tcp_sockets[i]->local_ip ||
             tcp_sockets[i]->local_ip == local_address))
            occupied = true;
    }
    if (tcp_bound_conflict(port, local_address, owner)) occupied = true;
    if (slot < 0 || occupied) {
        spin_unlock(&tcp_lock);
        for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++)
            kfree(listener->pending[i]);
        kfree(listener);
        kfree(file);
        return occupied ? OS_ERR_ADDR_IN_USE : OS_ERR_TOO_MANY_FILES;
    }
    tcp_sockets[slot] = listener;
    spin_unlock(&tcp_lock);
    file->file_ops = &tcp_file_ops;
    file->private_data = listener;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->fds[fd].file = file;
    task->fds[fd].flags = 0;
    return fd;
}

int net_tcp_listen_bound(uint16_t port, uint32_t local_address)
{
    return tcp_listen_bound_impl(port, local_address, NULL);
}

int net_tcp_listen(uint16_t port)
{
    return net_tcp_listen_bound(port, 0);
}

static int tcp_accept_peer(int listen_fd, udp_peer_t *peer_out,
                           uint32_t timeout_ms)
{
    pcb_t *task = get_current();
    tcp_socket_t *listener = tcp_fd_socket(listen_fd);
    if (!listener) return OS_ERR_BAD_FD;
    if (!timeout_ms) return OS_ERR_INVALID;
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->fds[i].file) { fd = i; break; }
    if (fd < 0) return OS_ERR_TOO_MANY_FILES;
    uint64_t started = hpet_counter_now();
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    for (;;) {
        if (listener->generation &&
            !generation_valid(listener->generation))
            return OS_ERR_NET_UNREACH;
        spin_lock(&tcp_lock);
        bool listening = listener->state == TCP_LISTEN;
        bool ready = false, free_slot = false;
        for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++) {
            tcp_socket_t *pending = listener->pending[i];
            if (pending && (pending->state == TCP_ESTABLISHED ||
                            pending->state == TCP_CLOSE_WAIT))
                ready = true;
        }
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
            if (!tcp_sockets[i]) free_slot = true;
        spin_unlock(&tcp_lock);
        if (!listening) return OS_ERR_INVALID;
        if (ready && free_slot) break;
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms)
            return NET_ERR_TIMEOUT;
        if (signal_pending_unblocked(get_current()))
            return NET_ERR_INTERRUPTED;
        wait_result_t wr = tcp_wait_for_change_until(&seen, started,
                                                     timeout_ms);
        if (wr == WAIT_TIMEOUT)
            return NET_ERR_TIMEOUT;
        if (wr == WAIT_INTERRUPTED)
            return NET_ERR_INTERRUPTED;
    }
    file_t *file = kmalloc(sizeof(*file));
    tcp_socket_t *replacement = kmalloc(sizeof(*replacement));
    if (!file || !replacement) {
        if (file) kfree(file);
        if (replacement) kfree(replacement);
        return OS_ERR_NO_MEMORY;
    }
    memset(file, 0, sizeof(*file));
    memset(replacement, 0, sizeof(*replacement));
    replacement->state = TCP_CLOSED;
    spin_lock(&tcp_lock);
    tcp_socket_t *accepted = NULL;
    unsigned pending_slot = TCP_LISTEN_BACKLOG;
    for (unsigned i = 0; i < TCP_LISTEN_BACKLOG; i++) {
        tcp_socket_t *candidate = listener->pending[i];
        if (candidate && (candidate->state == TCP_ESTABLISHED ||
                          candidate->state == TCP_CLOSE_WAIT) &&
            (!accepted || candidate->handshake_started <
                          accepted->handshake_started)) {
            accepted = candidate;
            pending_slot = i;
        }
    }
    int slot = -1;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
        if (!tcp_sockets[i] && slot < 0) slot = i;
    if (listener->state != TCP_LISTEN) {
        spin_unlock(&tcp_lock);
        kfree(file);
        kfree(replacement);
        return OS_ERR_INVALID;
    }
    if (!accepted) {
        spin_unlock(&tcp_lock);
        kfree(file);
        kfree(replacement);
        return NET_TCP_ERR_ACCEPT_RETRY;
    }
    if (slot < 0) {
        spin_unlock(&tcp_lock);
        kfree(file);
        kfree(replacement);
        return NET_TCP_ERR_ACCEPT_RETRY;
    }
    udp_peer_t peer = {.ip = accepted->remote_ip,
                       .port = accepted->remote_port};
    listener->pending[pending_slot] = replacement;
    tcp_sockets[slot] = accepted;
    spin_unlock(&tcp_lock);
    file->file_ops = &tcp_file_ops;
    file->private_data = accepted;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->fds[fd].file = file;
    task->fds[fd].flags = 0;
    *peer_out = peer;
    return fd;
}

int net_tcp_accept(int listen_fd, udp_peer_t *user_peer, uint32_t timeout_ms)
{
    if (!user_buffer_accessible(get_current()->cr3, user_peer,
                                sizeof(*user_peer), true))
        return OS_ERR_BAD_ADDRESS;
    udp_peer_t peer;
    int fd = tcp_accept_peer(listen_fd, &peer, timeout_ms);
    if (fd < 0) return fd;
    int copied = copy_to_user(user_peer, &peer, sizeof(peer));
    if (copied < 0) {
        (void)sys_close(fd);
        return copied;
    }
    return fd;
}

int net_tcp_set_failure_timeout(int fd, uint32_t timeout_ms)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock) return OS_ERR_BAD_FD;
    if (timeout_ms && timeout_ms < TCP_RTO_MIN_MS) return OS_ERR_INVALID;
    spin_lock(&tcp_lock);
    if (sock->state != TCP_ESTABLISHED && sock->state != TCP_CLOSE_WAIT) {
        spin_unlock(&tcp_lock);
        return OS_ERR_INVALID;
    }
    sock->data_failure_ms = timeout_ms;
    spin_unlock(&tcp_lock);
    if (tcp_event_ready) irq_event_signal(&tcp_event);
    poll_notify();
    return 0;
}

int net_tcp_set_nodelay(int fd, int enabled)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock) return OS_ERR_BAD_FD;
    if (enabled != 0 && enabled != 1) return OS_ERR_INVALID;
    spin_lock(&tcp_lock);
    if (sock->state != TCP_ESTABLISHED && sock->state != TCP_CLOSE_WAIT) {
        spin_unlock(&tcp_lock);
        return OS_ERR_INVALID;
    }
    sock->no_delay = enabled;
    spin_unlock(&tcp_lock);
    net_irq_notify();
    return 0;
}

int net_tcp_get_status(int fd, net_tcp_status_t *user_status)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock) return OS_ERR_BAD_FD;
    if (!user_buffer_accessible(get_current()->cr3, user_status,
                                sizeof(*user_status), true))
        return OS_ERR_BAD_ADDRESS;
    spin_lock(&tcp_lock);
    if (sock->state == TCP_LISTEN || sock->state == TCP_SYN_SENT) {
        spin_unlock(&tcp_lock);
        return OS_ERR_INVALID;
    }
    net_tcp_status_t status = {
        .failure_timeout_ms = sock->data_failure_ms,
        .current_retries = sock->rto_retries,
        .warning_count = sock->r1_warnings,
        .write_closed = sock->state == TCP_FIN_WAIT,
        .peer_eof = sock->peer_fin,
        .connection_closed = sock->state == TCP_CLOSED,
        .failure_reason = sock->icmp_hard ? NET_TCP_FAIL_ICMP :
                          sock->reset ? NET_TCP_FAIL_RESET :
                          sock->failure_reason,
        .local_error = sock->local_error,
    };
    uint32_t read_seq = sock->rcv_nxt - sock->rx_count - sock->peer_fin;
    if (sock->rcv_up_valid && (int32_t)(sock->rcv_up - read_seq) > 0)
        status.urgent_bytes = sock->rcv_up - read_seq;
    if (sock->sending) {
        uint32_t acked = sock->snd_una - sock->tx.base;
        if (acked > sock->tx.length) acked = sock->tx.length;
        status.accepted_pending_bytes = sock->tx.length - acked;
        status.unsent_bytes = sock->tx.length - sock->tx.sent;
    }
    spin_unlock(&tcp_lock);
    return copy_to_user(user_status, &status, sizeof(status));
}

static int tcp_connect_peer(udp_peer_t peer, uint32_t local_address,
                            uint16_t local_port, uint32_t timeout_ms,
                            posix_socket_t *owner)
{
    pcb_t *task = get_current();
    task->last_connect_error_valid = 0;
    if (!active_device) return OS_ERR_UNAVAILABLE;
    if (!timeout_ms) return OS_ERR_INVALID;
    uint64_t started = hpet_counter_now();
    if (!peer.port || peer.reserved) return OS_ERR_INVALID;
    route_choice_t route;
    if (route_lookup(peer.ip, local_address, 0, &route))
        return OS_ERR_NET_UNREACH;
    net_ipv4_config_t config = route.source;
    uint32_t generation = route.generation;
    uint32_t hop = route.route.next_hop;
    uint8_t mac[6];
    int arp_result = resolve_mac(hop, mac, &config, generation,
                                 started, timeout_ms);
    if (arp_result) return arp_result;
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->fds[i].file) { fd = i; break; }
    if (fd < 0) return OS_ERR_TOO_MANY_FILES;
    file_t *file = kmalloc(sizeof(*file));
    tcp_socket_t *sock = kmalloc(sizeof(*sock));
    if (!file || !sock) {
        if (file) kfree(file);
        if (sock) kfree(sock);
        return OS_ERR_NO_MEMORY;
    }
    memset(file, 0, sizeof(*file));
    memset(sock, 0, sizeof(*sock));
    sock->local_ip = config.address;
    sock->remote_ip = peer.ip;
    sock->remote_port = peer.port;
    sock->generation = generation;
    memcpy(sock->remote_mac, mac, 6);
    sock->snd_una = (uint32_t)hpet_counter_now() ^
                    peer.ip ^ (config.address << 7);
    sock->recover_seq = sock->snd_una;
    sock->snd_nxt = sock->snd_una + 1;
    sock->state = TCP_SYN_SENT;
    sock->rto_ms = TCP_RTO_MIN_MS;
    sock->data_failure_ms = TCP_DATA_FAILURE_MS;
    sock->rtt_seq = sock->snd_nxt;
    sock->rtt_sent_at = hpet_counter_now();
    sock->rtt_pending = 1;
    bool current_generation = generation_valid(generation);
    spin_lock(&tcp_lock);
    int slot = -1;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
        if (!tcp_sockets[i] && slot < 0) slot = i;
    for (unsigned tries = 0; tries < (local_port ? 1U : 16384U); tries++) {
        uint16_t candidate = local_port ? local_port : next_tcp_port++;
        if (!local_port && next_tcp_port < 49152) next_tcp_port = 49152;
        bool used = false;
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
            if (tcp_sockets[i] && tcp_sockets[i]->local_port == candidate)
                used = true;
        if (tcp_bound_conflict(candidate, config.address, owner))
            used = true;
        if (!used && tcp_time_wait_find(config.address, candidate,
                                        peer.ip, peer.port, generation))
            used = true;
        if (!used && tcp_fin_wait2_find(config.address, candidate,
                                       peer.ip, peer.port, generation))
            used = true;
        if (!used) { sock->local_port = candidate; break; }
    }
    if (slot < 0 || !sock->local_port ||
        !current_generation) {
        spin_unlock(&tcp_lock);
        kfree(sock);
        kfree(file);
        if (!current_generation) return OS_ERR_UNAVAILABLE;
        return slot < 0 ? OS_ERR_TOO_MANY_FILES : OS_ERR_ADDR_IN_USE;
    }
    tcp_sockets[slot] = sock;
    spin_unlock(&tcp_lock);
    file->file_ops = &tcp_file_ops;
    file->private_data = sock;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->fds[fd].file = file;
    task->fds[fd].flags = 0;

    uint8_t frame[14 + 20 + 32];
    size_t bytes = tcp_frame(frame, sock, sock->snd_una, TCP_SYN, NULL, 0);
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    uint32_t rto = TCP_RTO_MIN_MS;
    bool retransmitted = false;
    int failure = NET_ERR_TIMEOUT;
    for (;;) {
        bool current_generation = generation_valid(generation);
        spin_lock(&tcp_lock);
        tcp_state_t before_send = sock->state;
        bool icmp_failed = sock->icmp_hard;
        if (before_send == TCP_ESTABLISHED && retransmitted &&
            sock->rto_ms < 3000)
            sock->rto_ms = 3000;
        spin_unlock(&tcp_lock);
        if (before_send == TCP_ESTABLISHED) return fd;
        if (before_send == TCP_CLOSED) {
            failure = icmp_failed ? NET_ERR_ICMP : OS_ERR_CONN_RESET;
            goto failed;
        }
        if (signal_pending_unblocked(task)) {
            failure = NET_ERR_INTERRUPTED;
            goto failed;
        }
        uint64_t elapsed = hpet_elapsed_ms(started, hpet_counter_now());
        if ((timeout_ms != NET_TIMEOUT_INFINITE && elapsed >= timeout_ms) ||
            elapsed >= TCP_SYN_FAILURE_MS)
            break;
        if (!current_generation) {
            failure = OS_ERR_UNAVAILABLE;
            break;
        }
        int tx_status = send_data_frame(frame, bytes, generation);
        if (tx_status < 0) {
            failure = tx_status;
            break;
        }
        uint64_t sent = hpet_counter_now();
        for (;;) {
            spin_lock(&tcp_lock);
            tcp_state_t state = sock->state;
            bool icmp_failed = sock->icmp_hard;
            spin_unlock(&tcp_lock);
            if (state == TCP_ESTABLISHED) {
                if (retransmitted) {
                    spin_lock(&tcp_lock);
                    if (sock->rto_ms < 3000) sock->rto_ms = 3000;
                    spin_unlock(&tcp_lock);
                }
                return fd;
            }
            if (state == TCP_CLOSED) {
                failure = icmp_failed ? NET_ERR_ICMP : OS_ERR_CONN_RESET;
                goto failed;
            }
            if (signal_pending_unblocked(task)) {
                failure = NET_ERR_INTERRUPTED;
                goto failed;
            }
            uint64_t now = hpet_counter_now();
            uint64_t waited_ms = hpet_elapsed_ms(started, now);
            if ((timeout_ms != NET_TIMEOUT_INFINITE &&
                 waited_ms >= timeout_ms) ||
                waited_ms >= TCP_SYN_FAILURE_MS ||
                hpet_elapsed_ms(sent, now) >= rto) break;
            uint32_t wait_ms = rto -
                (uint32_t)hpet_elapsed_ms(sent, now);
            uint32_t failure_left = TCP_SYN_FAILURE_MS - (uint32_t)waited_ms;
            if (wait_ms > failure_left) wait_ms = failure_left;
            if (timeout_ms != NET_TIMEOUT_INFINITE) {
                uint32_t call_left = timeout_ms - (uint32_t)waited_ms;
                if (wait_ms > call_left) wait_ms = call_left;
            }
            wait_result_t wr = tcp_wait_for_change_until(&seen, now,
                                                         wait_ms);
            if (wr == WAIT_TIMEOUT)
                break;
        }
        elapsed = hpet_elapsed_ms(started, hpet_counter_now());
        if (elapsed >= timeout_ms || elapsed >= TCP_SYN_FAILURE_MS)
            break;
        bool advise = false;
        spin_lock(&tcp_lock);
        if (sock->state == TCP_SYN_SENT) {
            tcp_rto_backoff(sock);
            if (sock->rto_retries != UINT32_MAX) sock->rto_retries++;
            advise = sock->rto_retries == 3;
            if (advise && sock->r1_warnings != UINT32_MAX)
                sock->r1_warnings++;
            sock->syn_retransmitted = 1;
            rto = sock->rto_ms;
            retransmitted = true;
        }
        spin_unlock(&tcp_lock);
        if (advise)
            route_negative_advice(peer.ip, config.address, generation);
    }
failed:
    if (failure == NET_ERR_ICMP) {
        spin_lock(&tcp_lock);
        task->last_connect_error = sock->last_error;
        task->last_connect_error_valid = sock->error_valid;
        spin_unlock(&tcp_lock);
    }
    sys_close(fd);
    return failure;
}

/* Nonblocking connect registers the same TCP state as the blocking path,
 * but lets the network worker resolve ARP and drive SYN retries. */
static int tcp_start_async(udp_peer_t peer, uint32_t local_address,
                           uint16_t local_port, tcp_socket_t **out,
                           posix_socket_t *owner)
{
    route_choice_t route;
    if (route_lookup(peer.ip, local_address, 0, &route))
        return OS_ERR_NET_UNREACH;
    tcp_socket_t *sock = kmalloc(sizeof(*sock));
    if (!sock) return OS_ERR_NO_MEMORY;
    memset(sock, 0, sizeof(*sock));
    sock->local_ip = route.source.address;
    sock->remote_ip = peer.ip;
    sock->remote_port = peer.port;
    sock->generation = route.generation;
    sock->async_next_hop = route.route.next_hop;
    sock->async_config = route.source;
    sock->snd_una = (uint32_t)hpet_counter_now() ^
                    peer.ip ^ (sock->local_ip << 7);
    sock->recover_seq = sock->snd_una;
    sock->snd_nxt = sock->snd_una + 1;
    sock->state = TCP_SYN_SENT;
    sock->rto_ms = TCP_RTO_MIN_MS;
    sock->data_failure_ms = TCP_DATA_FAILURE_MS;
    sock->rtt_seq = sock->snd_nxt;
    sock->rtt_sent_at = hpet_counter_now();
    sock->rtt_pending = 1;
    sock->handshake_started = hpet_counter_now();
    sock->posix_async_connect = 1;
    spin_lock(&tcp_lock);
    int slot = -1;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
        if (!tcp_sockets[i] && slot < 0) slot = i;
    for (unsigned tries = 0; tries < (local_port ? 1U : 16384U); tries++) {
        uint16_t candidate = local_port ? local_port : next_tcp_port++;
        if (!local_port && next_tcp_port < 49152) next_tcp_port = 49152;
        bool used = false;
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++)
            if (tcp_sockets[i] && tcp_sockets[i]->local_port == candidate)
                used = true;
        if (tcp_bound_conflict(candidate, sock->local_ip, owner))
            used = true;
        if (!used && tcp_time_wait_find(sock->local_ip, candidate,
                                        peer.ip, peer.port, sock->generation))
            used = true;
        if (!used && tcp_fin_wait2_find(sock->local_ip, candidate,
                                        peer.ip, peer.port, sock->generation))
            used = true;
        if (!used) { sock->local_port = candidate; break; }
    }
    if (slot < 0 || !sock->local_port) {
        spin_unlock(&tcp_lock);
        kfree(sock);
        return slot < 0 ? OS_ERR_TOO_MANY_FILES : OS_ERR_ADDR_IN_USE;
    }
    tcp_sockets[slot] = sock;
    spin_unlock(&tcp_lock);
    *out = sock;
    net_irq_notify();
    return 0;
}

int net_tcp_connect_bound(const udp_peer_t *user_peer,
                           uint32_t local_address, uint32_t timeout_ms)
{
    if (!user_buffer_accessible(get_current()->cr3, user_peer,
                                sizeof(*user_peer), false))
        return OS_ERR_BAD_ADDRESS;
    return tcp_connect_peer(*user_peer, local_address, 0, timeout_ms, NULL);
}

int net_tcp_connect(const udp_peer_t *user_peer, uint32_t timeout_ms)
{
    return net_tcp_connect_bound(user_peer, 0, timeout_ms);
}

/* The range is already reserved in snd_nxt. Retransmissions start at the
 * first byte not cumulatively acknowledged, and never hold tcp_lock while
 * asking the NIC to transmit. */
static int tcp_send_range(tcp_socket_t *sock, const uint8_t *data,
                          uint32_t first, uint32_t end, size_t offset)
{
    while ((int32_t)(end - first) > 0) {
        uint8_t frame[NET_ETH_FRAME_MAX];
        spin_lock(&tcp_lock);
        if (sock->state != TCP_ESTABLISHED &&
            sock->state != TCP_CLOSE_WAIT) {
            spin_unlock(&tcp_lock);
            return OS_ERR_IO;
        }
        if ((int32_t)(sock->snd_una - first) > 0) {
            size_t skipped = sock->snd_una - first;
            first = sock->snd_una;
            offset += skipped;
        }
        if ((int32_t)(end - first) <= 0) {
            spin_unlock(&tcp_lock);
            break;
        }
        size_t piece = end - first;
        if (piece > sock->remote_mss) piece = sock->remote_mss;
        uint8_t flags = TCP_ACK | TCP_PSH;
        if (sock->snd_up_valid &&
            (int32_t)(sock->snd_up - first) > 0)
            flags |= TCP_URG;
        size_t frame_bytes = piece ? tcp_frame(frame, sock, first,
            flags, data + offset, piece) : 0;
        spin_unlock(&tcp_lock);
        if (!piece) break;
        int result = send_data_frame(frame, frame_bytes, sock->generation);
        if (result < 0) return result;
        first += (uint32_t)piece;
        offset += piece;
    }
    return 0;
}

/* One bounded network-thread send action. TCP packet reception may advance
 * the ACK/window under tcp_lock. Return 2 when all accepted bytes are
 * acknowledged, 1 after a segment, 0 while waiting, OS_ERR_* on failure. */
static int tcp_tx_step(tcp_socket_t *sock, bool *space_freed)
{
    tcp_tx_state_t *tx = &sock->tx;
    spin_lock(&tcp_lock);
    bool dead = sock->state != TCP_ESTABLISHED &&
                sock->state != TCP_CLOSE_WAIT;
    uint32_t unacked = sock->snd_una;
    uint32_t next = sock->snd_nxt;
    uint32_t rto = sock->rto_ms ? sock->rto_ms : TCP_RTO_MIN_MS;
    uint32_t mss = sock->remote_mss;
    uint32_t window = sock->remote_window;
    uint32_t failure_ms = sock->data_failure_ms;
    uint64_t last_reply_at = tx->last_reply_at;
    bool fast_retransmit = sock->fast_retransmit_pending;
    bool force_retransmit = sock->fast_retransmit_forced;
    sock->fast_retransmit_pending = 0;
    sock->fast_retransmit_forced = 0;
    spin_unlock(&tcp_lock);
    if (dead) return OS_ERR_IO;
    /* Keep confirmed bytes from pinning the front of the bounded send
     * buffer. tx_busy excludes appends while copying; tcp_lock publishes
     * base/length/sent together for tcp_get_status. */
    if (unacked != tx->base) {
        size_t confirmed = (size_t)(unacked - tx->base);
        if (confirmed > tx->sent || confirmed > tx->length)
            return OS_ERR_IO;
        memmove(tx->data, tx->data + confirmed, tx->length - confirmed);
        spin_lock(&tcp_lock);
        tx->base = unacked;
        tx->length -= confirmed;
        tx->sent -= confirmed;
        spin_unlock(&tcp_lock);
        *space_freed = true;
    }
    if (unacked == tx->base + tx->length) return 2;

    uint64_t now = hpet_counter_now();
    if (unacked != tx->observed_una) {
        tx->observed_una = unacked;
        tx->last_progress_at = now;
        tx->timer_started = unacked == next ? 0 : now;
    } else if (unacked == next) {
        tx->timer_started = 0;
    }
    if (window) {
        if (tx->zero_window_started && unacked != next)
            tx->timer_started = now;
        tx->zero_window_started = 0;
        tx->probe_interval = TCP_RTO_MIN_MS;
    } else if (!tx->zero_window_started) {
        tx->zero_window_started = now;
        tx->probe_interval = rto;
    }
    /* A responsive peer may hold its offered window closed indefinitely.
     * Without replies or cumulative progress, eventually release the
     * bounded retained send buffer and report a failed connection. */
    if (failure_ms &&
        hpet_elapsed_ms(window ? tx->last_progress_at : last_reply_at,
                        now) >= failure_ms) {
        spin_lock(&tcp_lock);
        if (sock->state != TCP_CLOSED)
            sock->failure_reason = NET_TCP_FAIL_TIMEOUT;
        spin_unlock(&tcp_lock);
        return OS_ERR_TIMEOUT;
    }
    if (!window) tx->sws_started = 0;
    if (fast_retransmit && unacked != next && window) {
        uint32_t first = unacked;
        uint32_t piece = mss < next - unacked ? mss : next - unacked;
        spin_lock(&tcp_lock);
        if (sock->snd_una != unacked || sock->snd_nxt != next) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        bool sack_loss = tcp_sack_find_lost(sock, &first, &piece);
        if (!sack_loss && !force_retransmit) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        uint32_t offset = first - unacked;
        if (offset >= sock->remote_window) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        if (piece > sock->remote_window - offset)
            piece = sock->remote_window - offset;
        bool sack_recovery = sock->fast_recovery &&
                             sock->sack_recovery_active && tx->sack_bitmap;
        if (sack_recovery && !force_retransmit &&
            tcp_sack_pipe(sock) + piece > sock->ssthresh) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        if (tx->retransmit_bitmap)
            tcp_tx_bitmap_fill(tx->retransmit_bitmap, first, piece, true);
        if (sack_recovery && force_retransmit)
            sock->sack_rescue_after = first + piece - 1;
        if (sack_recovery) {
            uint32_t next_loss, next_length;
            if (tcp_sack_find_lost(sock, &next_loss, &next_length) &&
                tcp_sack_pipe(sock) + next_length <= sock->ssthresh)
                sock->fast_retransmit_pending = 1;
        }
        spin_unlock(&tcp_lock);
        int result = tcp_send_range(sock, tx->data, first, first + piece,
                                    (size_t)(first - tx->base));
        if (result < 0) return result;
        tx->timer_started = hpet_counter_now();
        return 1;
    }
    if (!window && hpet_elapsed_ms(tx->zero_window_started, now) >=
                   tx->probe_interval) {
        uint32_t first = unacked;
        size_t offset = (size_t)(first - tx->base);
        if (unacked == next && tx->sent < tx->length) {
            /* The probe byte becomes ordinary unacknowledged data if the
             * receiver reopens the window before it arrives. */
            bool reserved = false;
            spin_lock(&tcp_lock);
            if (!sock->remote_window && sock->snd_una == unacked &&
                sock->snd_nxt == next) {
                sock->snd_nxt++;
                tx->sent++;
                reserved = true;
            }
            spin_unlock(&tcp_lock);
            if (!reserved) return 0;
        } else if (unacked == next) {
            return 0;
        }
        int result = tcp_send_range(sock, tx->data, first, first + 1, offset);
        if (result < 0) return result;
        tx->zero_window_started = hpet_counter_now();
        tx->probe_interval = tx->probe_interval >= TCP_RTO_MAX_MS / 2 ?
                             TCP_RTO_MAX_MS : tx->probe_interval * 2;
        return 1;
    }
    if (window && unacked != next && tx->timer_started &&
        hpet_elapsed_ms(tx->timer_started, now) >= rto) {
        spin_lock(&tcp_lock);
        if (sock->snd_una != unacked) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        uint32_t piece = sock->remote_mss;
        tcp_rto_backoff(sock);
        if (sock->rto_retries != UINT32_MAX) sock->rto_retries++;
        bool advise = sock->rto_retries == 3;
        if (advise && sock->r1_warnings != UINT32_MAX)
            sock->r1_warnings++;
        uint32_t destination = sock->remote_ip;
        uint32_t local_address = sock->local_ip;
        uint32_t generation = sock->generation;
        spin_unlock(&tcp_lock);
        if (advise)
            route_negative_advice(destination, local_address, generation);
        if (!piece) return OS_ERR_IO;
        if (piece > next - unacked) piece = next - unacked;
        int result = tcp_send_range(sock, tx->data, unacked, unacked + piece,
                                    (size_t)(unacked - tx->base));
        if (result < 0) return result;
        tx->timer_started = hpet_counter_now();
        return 1;
    }
    if (tx->sent < tx->length) {
        size_t piece = 0;
        uint32_t first = 0;
        spin_lock(&tcp_lock);
        if (sock->state == TCP_ESTABLISHED ||
            sock->state == TCP_CLOSE_WAIT) {
            uint32_t flight = sock->snd_nxt - sock->snd_una;
            /* In SACK recovery, confirmed out-of-order bytes no longer use
             * congestion credit. The peer's right window edge still uses
             * cumulative ACKs, so new data must satisfy both budgets.
             * Without SACK, Limited Transmit may exceed cwnd by two MSS. */
            bool sack_recovery = sock->fast_recovery &&
                                 sock->sack_recovery_active && tx->sack_bitmap;
            uint32_t congestion_limit = sack_recovery ? sock->ssthresh :
                sock->cwnd +
                (uint32_t)sock->limited_transmit * sock->remote_mss;
            uint32_t congestion_used = sack_recovery ?
                tcp_sack_pipe(sock) : flight;
            uint32_t available = congestion_limit > congestion_used ?
                                 congestion_limit - congestion_used : 0;
            uint32_t receiver_available =
                sock->remote_window > flight ? sock->remote_window - flight : 0;
            if (available > receiver_available)
                available = receiver_available;
            if (!flight && sock->last_data_activity_at &&
                hpet_elapsed_ms(sock->last_data_activity_at,
                                hpet_counter_now()) >=
                    (sock->rto_ms ? sock->rto_ms : TCP_RTO_MIN_MS)) {
                uint32_t restart = tcp_initial_cwnd(sock->remote_mss);
                if (sock->cwnd > restart) sock->cwnd = restart;
                if (available > sock->cwnd) available = sock->cwnd;
            }
            if (available && sock->remote_mss) {
                piece = tx->length - tx->sent;
                if (piece > sock->remote_mss) piece = sock->remote_mss;
                if (piece > available) piece = available;
                /* Nagle: while older data is in flight, hold a short
                 * segment until it can be joined with subsequent writes.
                 * Full MSS segments and TCP_NODELAY bypass this gate. */
                if (!sock->no_delay &&
                    (!sock->snd_up_valid ||
                     (int32_t)(sock->snd_up - sock->snd_nxt) <= 0) &&
                    flight &&
                    piece < sock->remote_mss)
                    piece = 0;
                /* Sender SWS avoidance: a short segment is useful when it
                 * finishes a pushed write, opens a substantial fraction of
                 * the peer's largest window, or has waited 200 ms. */
                if (piece && piece < sock->remote_mss &&
                    !(flight == 0 && piece == tx->length - tx->sent) &&
                    !(flight == 0 && piece >= (sock->max_window + 1U) / 2) &&
                    !(tx->sws_started &&
                      hpet_elapsed_ms(tx->sws_started, now) >=
                          TCP_SWS_OVERRIDE_MS)) {
                    if (!tx->sws_started) tx->sws_started = now;
                    piece = 0;
                }
                if (piece) {
                    tx->sws_started = 0;
                    first = sock->snd_nxt;
                    sock->snd_nxt += (uint32_t)piece;
                    if (!sock->rtt_pending) {
                        sock->rtt_seq = sock->snd_nxt;
                        sock->rtt_sent_at = hpet_counter_now();
                        sock->rtt_pending = 1;
                    }
                    sock->last_data_activity_at = hpet_counter_now();
                }
            }
        }
        spin_unlock(&tcp_lock);
        if (piece) {
            int result = tcp_send_range(sock, tx->data, first,
                                        first + (uint32_t)piece, tx->sent);
            if (result < 0) return result;
            spin_lock(&tcp_lock);
            tx->sent += piece;
            spin_unlock(&tcp_lock);
            if (!tx->timer_started) tx->timer_started = hpet_counter_now();
            return 1;
        }
    }
    /* NextSeg's fallback cases run only after no proven loss or new data
     * could be sent. A rescue is permitted once per recovery round. */
    spin_lock(&tcp_lock);
    bool sack_recovery = sock->fast_recovery &&
                         sock->sack_recovery_active &&
                         tx->sack_bitmap && sock->remote_mss;
    uint32_t first = 0, piece = 0;
    bool rescue = false;
    if (sack_recovery &&
        tcp_sack_pipe(sock) + sock->remote_mss <= sock->ssthresh) {
        if (!tcp_sack_find_uncertain(sock, &first, &piece)) {
            rescue = tcp_sack_find_rescue(sock, &first, &piece);
        }
        if (piece && first - sock->snd_una < sock->remote_window) {
            uint32_t available = sock->remote_window -
                                 (first - sock->snd_una);
            if (piece > available) piece = available;
            tcp_tx_bitmap_fill(tx->retransmit_bitmap, first, piece, true);
            if (rescue) sock->sack_rescue_sent = 1;
        } else {
            piece = 0;
        }
    }
    spin_unlock(&tcp_lock);
    if (piece) {
        int result = tcp_send_range(sock, tx->data, first, first + piece,
                                    (size_t)(first - tx->base));
        if (result < 0) return result;
        tx->timer_started = hpet_counter_now();
        return 1;
    }
    return 0;
}

static int tcp_send_internal(int fd, const void *user_data, size_t length,
                             uint32_t timeout_ms, bool urgent)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock) return OS_ERR_BAD_FD;
    if (!length || !timeout_ms) return OS_ERR_INVALID;
    if (length > TCP_SEND_MAX) return OS_ERR_TOO_LARGE;
    if (sock->generation && !generation_valid(sock->generation))
        return OS_ERR_UNAVAILABLE;
    if (!user_buffer_accessible(get_current()->cr3, user_data,
                                length, false)) return OS_ERR_BAD_ADDRESS;
    uint8_t *data = kmalloc(length);
    if (!data) return OS_ERR_NO_MEMORY;
    memcpy(data, user_data, length);
    uint8_t *buffer = NULL;
    uint64_t started = hpet_counter_now();
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    bool interrupted = false;
    bool no_memory = false;
    bool connection_dead = false;
    int closed_error = OS_ERR_UNCLASSIFIED;
    for (;;) {
        spin_lock(&tcp_lock);
        bool dead = sock->state != TCP_ESTABLISHED &&
                    sock->state != TCP_CLOSE_WAIT;
        if (!dead && !sock->sending && !sock->tx_busy && buffer) {
            memcpy(buffer, data, length);
            sock->tx.data = buffer;
            sock->tx.sack_bitmap = buffer + TCP_TX_BUFFER_BYTES;
            sock->tx.retransmit_bitmap = sock->tx.sack_bitmap +
                                         TCP_TX_BITMAP_BYTES;
            sock->tx.length = length;
            sock->tx.sent = 0;
            sock->tx.base = sock->snd_nxt;
            sock->tx.sack_highest = sock->snd_nxt;
            sock->tx.observed_una = sock->snd_nxt;
            sock->tx.timer_started = 0;
            sock->tx.zero_window_started = 0;
            sock->tx.sws_started = 0;
            sock->tx.probe_interval = TCP_RTO_MIN_MS;
            sock->tx.last_progress_at = hpet_counter_now();
            sock->tx.last_reply_at = sock->tx.last_progress_at;
            sock->sending = 2;
            if (urgent) {
                sock->snd_up = sock->tx.base + (uint32_t)sock->tx.length;
                sock->snd_up_valid = 1;
            }
            buffer = NULL;
            spin_unlock(&tcp_lock);
            kfree(data);
            net_irq_notify();
            return (int)length;
        }
        if (!dead && sock->sending == 2 && !sock->tx_busy &&
            sock->tx.length + length <= TCP_TX_BUFFER_BYTES) {
            uint32_t added_at = sock->tx.base + (uint32_t)sock->tx.length;
            tcp_tx_bitmap_fill(sock->tx.sack_bitmap, added_at, length, false);
            tcp_tx_bitmap_fill(sock->tx.retransmit_bitmap, added_at,
                               length, false);
            memcpy(sock->tx.data + sock->tx.length, data, length);
            sock->tx.length += length;
            if (urgent) {
                sock->snd_up = sock->tx.base + (uint32_t)sock->tx.length;
                sock->snd_up_valid = 1;
            }
            spin_unlock(&tcp_lock);
            kfree(data);
            if (buffer) kfree(buffer);
            net_irq_notify();
            return (int)length;
        }
        bool need_buffer = !dead && !sock->sending && !buffer;
        if (dead) {
            connection_dead = true;
            closed_error = sock->state == TCP_CLOSED ?
                           tcp_closed_error(sock) :
                           sock->state == TCP_FIN_WAIT ?
                           OS_ERR_BROKEN_PIPE : OS_ERR_INVALID;
        }
        spin_unlock(&tcp_lock);
        if (dead) break;
        if (need_buffer) {
            buffer = kmalloc(TCP_TX_BUFFER_BYTES +
                             2U * TCP_TX_BITMAP_BYTES);
            if (!buffer) { no_memory = true; break; }
            memset(buffer + TCP_TX_BUFFER_BYTES, 0,
                   2U * TCP_TX_BITMAP_BYTES);
            continue;
        }
        if (signal_pending_unblocked(get_current())) {
            interrupted = true;
            break;
        }
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms) break;
        (void)tcp_wait_for_change_until(&seen, started, timeout_ms);
    }
    kfree(data);
    if (buffer) kfree(buffer);
    if (interrupted) return NET_ERR_INTERRUPTED;
    if (no_memory) return OS_ERR_NO_MEMORY;
    if (connection_dead) return closed_error;
    return timeout_ms != NET_TIMEOUT_INFINITE &&
           hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms ?
           NET_ERR_TIMEOUT : NET_ERR_FAILURE;
}

int net_tcp_send(int fd, const void *data, size_t length,
                 uint32_t timeout_ms)
{
    return tcp_send_internal(fd, data, length, timeout_ms, false);
}

int net_tcp_send_urgent(int fd, const void *data, size_t length,
                        uint32_t timeout_ms)
{
    return tcp_send_internal(fd, data, length, timeout_ms, true);
}

static int tcp_recv_buffer(int fd, void *data_out, size_t capacity,
                           uint32_t timeout_ms, bool user_data)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock) return OS_ERR_BAD_FD;
    if (!capacity) return OS_ERR_INVALID;
    if (capacity > TCP_RECV_MAX) return OS_ERR_TOO_LARGE;
    if (user_data && !user_buffer_accessible(get_current()->cr3, data_out,
                                              capacity, true))
        return OS_ERR_BAD_ADDRESS;
    uint64_t started = hpet_counter_now();
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    uint8_t data[TCP_RECV_MAX], ack[14 + 20 + 60];
    for (;;) {
        size_t count = 0, ack_bytes = 0;
        spin_lock(&tcp_lock);
        if (sock->state == TCP_LISTEN || sock->state == TCP_SYN_SENT ||
            sock->state == TCP_SYN_RECEIVED) {
            spin_unlock(&tcp_lock);
            return OS_ERR_INVALID;
        }
        if (sock->posix_read_closed) {
            spin_unlock(&tcp_lock);
            return 0;
        }
        if (sock->rx_count) {
            uint32_t advertised = tcp_receive_window(sock);
            count = sock->rx_count < capacity ? sock->rx_count : capacity;
            for (size_t n = 0; n < count; n++)
                data[n] = sock->rx[(sock->rx_head + n) % TCP_RECEIVE_BYTES];
            sock->rx_head = (sock->rx_head + count) % TCP_RECEIVE_BYTES;
            sock->rx_count -= count;
            uint32_t available = TCP_RECEIVE_BYTES - sock->rx_count;
            if (!sock->receive_window_scale &&
                available > TCP_UNSCALED_WINDOW)
                available = TCP_UNSCALED_WINDOW;
            if (available > advertised &&
                available - advertised >= TCP_RX_UPDATE_THRESHOLD) {
                sock->rcv_adv_right = sock->rcv_nxt + available;
                sock->rcv_update_pending_at = 0;
                ack_bytes = tcp_sack_ack_frame(ack, sock);
            } else if (available > advertised &&
                       advertised < TCP_RX_UPDATE_THRESHOLD &&
                       !sock->rcv_update_pending_at) {
                sock->rcv_update_pending_at = hpet_counter_now();
            }
        }
        bool eof = sock->peer_fin, dead = sock->state == TCP_CLOSED;
        int closed_error = dead ? tcp_closed_error(sock) : 0;
        spin_unlock(&tcp_lock);
        if (ack_bytes)
            send_control_frame(ack, ack_bytes, sock->generation);
        if (count) {
            if (user_data) {
                int copied = copy_to_user(data_out, data, count);
                if (copied < 0) return copied;
            } else {
                memcpy(data_out, data, count);
            }
            return count;
        }
        if (eof) return 0;
        if (dead) return closed_error;
        net_device_t *device = device_from_generation(sock->generation);
        if (!device || !generation_valid(sock->generation) ||
            !device->link_up(device->context))
            return OS_ERR_UNAVAILABLE;
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms)
            return NET_ERR_TIMEOUT;
        if (signal_pending_unblocked(get_current()))
            return NET_ERR_INTERRUPTED;
        wait_result_t wr = tcp_wait_for_change_until(&seen, started,
                                                     timeout_ms);
        if (wr == WAIT_TIMEOUT)
            return NET_ERR_TIMEOUT;
        if (wr == WAIT_INTERRUPTED)
            return NET_ERR_INTERRUPTED;
    }
}

int net_tcp_recv(int fd, void *user_data, size_t capacity,
                 uint32_t timeout_ms)
{
    return tcp_recv_buffer(fd, user_data, capacity, timeout_ms, true);
}

static int tcp_shutdown_write_sock(tcp_socket_t *sock,
                                   uint32_t timeout_ms)
{
    uint64_t started = hpet_counter_now();
    uint64_t seen = tcp_event_ready ? irq_event_sequence(&tcp_event) : 0;
    for (;;) {
        spin_lock(&tcp_lock);
        uint8_t sending = sock->sending;
        bool dead = sock->state == TCP_CLOSED;
        int closed_error = dead ? tcp_closed_error(sock) : 0;
        spin_unlock(&tcp_lock);
        if (!sending) break;
        if (dead) return closed_error;
        if (sending == 1) return OS_ERR_BUSY;
        if (timeout_ms != NET_TIMEOUT_INFINITE &&
            hpet_elapsed_ms(started, hpet_counter_now()) >= timeout_ms)
            return NET_ERR_TIMEOUT;
        if (signal_pending_unblocked(get_current()))
            return NET_ERR_INTERRUPTED;
        wait_result_t wr = tcp_wait_for_change_until(&seen, started,
                                                     timeout_ms);
        if (wr == WAIT_TIMEOUT)
            return NET_ERR_TIMEOUT;
        if (wr == WAIT_INTERRUPTED)
            return NET_ERR_INTERRUPTED;
    }
    uint8_t frame[14 + 20 + 20];
    size_t bytes = 0;
    spin_lock(&tcp_lock);
    if (sock->sending) {
        spin_unlock(&tcp_lock);
        return OS_ERR_BUSY;
    }
    if (sock->state == TCP_ESTABLISHED || sock->state == TCP_CLOSE_WAIT) {
        sock->active_closer = sock->state == TCP_ESTABLISHED;
        bytes = tcp_frame(frame, sock, sock->snd_nxt,
                          TCP_FIN | TCP_ACK, NULL, 0);
        sock->snd_nxt++;
        sock->rtt_seq = sock->snd_nxt;
        sock->rtt_sent_at = hpet_counter_now();
        sock->rtt_pending = 1;
        sock->state = TCP_FIN_WAIT;
    } else if (sock->state == TCP_FIN_WAIT && !sock->fin_acked) {
        /* A previous call may have timed out after sending FIN. Retrying
         * the shutdown must reuse its sequence number, not consume another. */
        bytes = tcp_frame(frame, sock, sock->snd_nxt - 1,
                          TCP_FIN | TCP_ACK, NULL, 0);
    } else if (sock->state == TCP_FIN_WAIT && sock->fin_acked) {
        sock->graceful_close = 1;
    } else {
        int error = sock->state == TCP_CLOSED ?
                    tcp_closed_error(sock) : OS_ERR_INVALID;
        spin_unlock(&tcp_lock);
        return error;
    }
    spin_unlock(&tcp_lock);
    if (bytes) {
        int sent = send_data_frame(frame, bytes, sock->generation);
        if (sent < 0) return sent;
        uint64_t timer_started = hpet_counter_now();
        for (;;) {
            spin_lock(&tcp_lock);
            bool acked = sock->fin_acked;
            bool dead = sock->state == TCP_CLOSED;
            int closed_error = dead ? tcp_closed_error(sock) : 0;
            if (acked && !dead) sock->graceful_close = 1;
            uint32_t rto = sock->rto_ms ? sock->rto_ms : TCP_RTO_MIN_MS;
            spin_unlock(&tcp_lock);
            if (acked && !dead) return 0;
            if (dead) return closed_error;
            uint64_t now = hpet_counter_now();
            if (timeout_ms != NET_TIMEOUT_INFINITE &&
                hpet_elapsed_ms(started, now) >= timeout_ms)
                return NET_ERR_TIMEOUT;
            if (!acked && hpet_elapsed_ms(timer_started, now) >= rto) {
                size_t retry_bytes = 0;
                uint32_t generation = 0;
                spin_lock(&tcp_lock);
                if (!sock->fin_acked && sock->state == TCP_FIN_WAIT) {
                    tcp_rto_backoff(sock);
                    /* Reuse the FIN sequence, but acknowledge any data or
                     * FIN received since the previous transmission. */
                    retry_bytes = tcp_frame(frame, sock, sock->snd_nxt - 1,
                                            TCP_FIN | TCP_ACK, NULL, 0);
                    generation = sock->generation;
                }
                spin_unlock(&tcp_lock);
                if (retry_bytes) {
                    sent = send_data_frame(frame, retry_bytes, generation);
                    if (sent < 0) return sent;
                }
                timer_started = hpet_counter_now();
                continue;
            }
            if (signal_pending_unblocked(get_current()))
                return NET_ERR_INTERRUPTED;
            wait_result_t wr = tcp_wait_for_change_until(&seen, started,
                                                         timeout_ms);
            if (wr == WAIT_TIMEOUT)
                return NET_ERR_TIMEOUT;
            if (wr == WAIT_INTERRUPTED)
                return NET_ERR_INTERRUPTED;
        }
    }
    return 0;
}

int net_tcp_shutdown_write(int fd, uint32_t timeout_ms)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    return sock ? tcp_shutdown_write_sock(sock, timeout_ms) : OS_ERR_BAD_FD;
}

int net_tcp_close(int fd, uint32_t timeout_ms)
{
    if (!tcp_fd_socket(fd)) return OS_ERR_BAD_FD;
    int result = net_tcp_shutdown_write(fd, timeout_ms);
    int closed = sys_close(fd);
    if (closed < 0) return closed;
    return result;
}

void net_receive(net_device_t *device, const uint8_t *frame, size_t length)
{
    if (!device || !frame || length < 14 ||
        length > NET_ETH_FRAME_MAX)
        return;
    uint16_t type = be16(frame + 12);
    if (type == ETH_ARP)
        receive_arp(device, frame, length);
    else if (type == ETH_IPV4)
        receive_ipv4(device, frame, length);
}

/* Bounded send buffers that outlive a timed-out tcp_send are owned by the
 * network thread. Never hold tcp_lock across the NIC; release waits for the
 * brief tx_busy period before freeing a socket. */
static void tcp_drain_accepted(void)
{
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        spin_lock(&tcp_lock);
        tcp_socket_t *sock = tcp_sockets[i];
        if (!sock || sock->sending != 2 || sock->tx_busy ||
            sock->releasing) {
            spin_unlock(&tcp_lock);
            continue;
        }
        sock->tx_busy = 1;
        spin_unlock(&tcp_lock);

        int step = 0;
        bool space_freed = false;
        for (unsigned action = 0; action < 16; action++) {
            step = tcp_tx_step(sock, &space_freed);
            if (step != 1) break;
        }
        uint8_t *finished_data = NULL;
        spin_lock(&tcp_lock);
        bool notify = step == 2 || step < 0 || sock->releasing;
        if (notify) {
            if (step < 0) {
                if (!sock->reset && !sock->icmp_hard &&
                    !sock->failure_reason) {
                    sock->failure_reason = NET_TCP_FAIL_LOCAL;
                    sock->local_error = step == OS_ERR_UNCLASSIFIED ?
                                        OS_ERR_IO : step;
                }
                sock->state = TCP_CLOSED;
            }
            finished_data = sock->tx.data;
            sock->tx.data = NULL;
            sock->tx.sack_bitmap = NULL;
            sock->tx.retransmit_bitmap = NULL;
            sock->sending = 0;
        }
        sock->tx_busy = 0;
        spin_unlock(&tcp_lock);
        if ((notify || space_freed) && tcp_event_ready)
            irq_event_signal(&tcp_event);
        if (notify || space_freed) poll_notify();
        if (finished_data) kfree(finished_data);
    }
}

/* Small frees do not each generate a window update. When the advertised
 * window is almost closed, a short override avoids waiting forever for an
 * application that reads a little and then blocks for more input. */
static void tcp_flush_receive_windows(void)
{
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        uint8_t frame[14 + 20 + 60];
        size_t bytes = 0;
        uint32_t generation = 0;
        spin_lock(&tcp_lock);
        tcp_socket_t *sock = tcp_sockets[i];
        if (sock && sock->rcv_update_pending_at &&
            hpet_elapsed_ms(sock->rcv_update_pending_at,
                            hpet_counter_now()) >= TCP_SWS_OVERRIDE_MS) {
            sock->rcv_update_pending_at = 0;
            uint32_t advertised = tcp_receive_window(sock);
            uint32_t available = TCP_RECEIVE_BYTES - sock->rx_count;
            if (!sock->receive_window_scale &&
                available > TCP_UNSCALED_WINDOW)
                available = TCP_UNSCALED_WINDOW;
            if ((sock->state == TCP_ESTABLISHED ||
                 sock->state == TCP_CLOSE_WAIT) &&
                available > advertised) {
                sock->rcv_adv_right = sock->rcv_nxt + available;
                generation = sock->generation;
                bytes = tcp_sack_ack_frame(frame, sock);
            }
        }
        spin_unlock(&tcp_lock);
        if (bytes) send_control_frame(frame, bytes, generation);
    }
}

/* Passive opens have no syscall waiting on their SYN/ACK. Drive their RTO
 * from the network worker, and release unanswered preallocated queue slots
 * when the SYN failure deadline is reached. */
static uint32_t tcp_retransmit_passive_syns(void)
{
    uint32_t next_wait_ms = UINT32_MAX;
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        for (unsigned j = 0; j < TCP_LISTEN_BACKLOG; j++) {
            uint8_t frame[14 + 20 + 32];
            size_t bytes = 0;
            uint32_t generation = 0, destination = 0, local_address = 0;
            bool advise = false;
            spin_lock(&tcp_lock);
            tcp_socket_t *listener = tcp_sockets[i];
            tcp_socket_t *pending = listener &&
                listener->state == TCP_LISTEN ? listener->pending[j] : NULL;
            if (pending && pending->state == TCP_SYN_RECEIVED) {
                uint64_t now = hpet_counter_now();
                if (hpet_elapsed_ms(pending->handshake_started, now) >=
                    TCP_SYN_FAILURE_MS) {
                    pending->state = TCP_CLOSED;
                } else if (hpet_elapsed_ms(pending->syn_last_sent_at, now) >=
                           pending->rto_ms) {
                    tcp_rto_backoff(pending);
                    if (pending->rto_retries != UINT32_MAX)
                        pending->rto_retries++;
                    advise = pending->rto_retries == 3;
                    if (advise && pending->r1_warnings != UINT32_MAX)
                        pending->r1_warnings++;
                    pending->syn_retransmitted = 1;
                    pending->syn_last_sent_at = now;
                    generation = pending->generation;
                    destination = pending->remote_ip;
                    local_address = pending->local_ip;
                    bytes = tcp_frame(frame, pending, pending->snd_una,
                                      TCP_SYN | TCP_ACK, NULL, 0);
                }
                if (pending->state == TCP_SYN_RECEIVED) {
                    uint64_t failure_elapsed =
                        hpet_elapsed_ms(pending->handshake_started, now);
                    uint64_t rto_elapsed =
                        hpet_elapsed_ms(pending->syn_last_sent_at, now);
                    uint32_t failure_left = failure_elapsed < TCP_SYN_FAILURE_MS ?
                        TCP_SYN_FAILURE_MS - (uint32_t)failure_elapsed : 1;
                    uint32_t rto_left = rto_elapsed < pending->rto_ms ?
                        pending->rto_ms - (uint32_t)rto_elapsed : 1;
                    uint32_t due = failure_left < rto_left ?
                                   failure_left : rto_left;
                    if (due < next_wait_ms) next_wait_ms = due;
                }
            }
            spin_unlock(&tcp_lock);
            if (advise)
                route_negative_advice(destination, local_address, generation);
            if (bytes) send_control_frame(frame, bytes, generation);
        }
    }
    return next_wait_ms;
}

static uint32_t tcp_drive_async_connects(void)
{
    uint32_t next_wait_ms = UINT32_MAX;
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
        spin_lock(&tcp_lock);
        tcp_socket_t *sock = tcp_sockets[i];
        if (!sock || !sock->posix_async_connect ||
            sock->state != TCP_SYN_SENT || sock->releasing || sock->tx_busy) {
            spin_unlock(&tcp_lock);
            continue;
        }
        uint64_t now = hpet_counter_now();
        if (hpet_elapsed_ms(sock->handshake_started, now) >=
            TCP_SYN_FAILURE_MS) {
            sock->failure_reason = NET_TCP_FAIL_TIMEOUT;
            sock->state = TCP_CLOSED;
            spin_unlock(&tcp_lock);
            if (tcp_event_ready) irq_event_signal(&tcp_event);
            poll_notify();
            continue;
        }
        sock->tx_busy = 1; /* close waits until this worker releases it. */
        bool mac_ready = sock->async_mac_ready;
        uint64_t last_syn = sock->syn_last_sent_at;
        uint32_t rto = sock->rto_ms;
        uint32_t hop = sock->async_next_hop;
        uint32_t generation = sock->generation;
        net_ipv4_config_t config = sock->async_config;
        spin_unlock(&tcp_lock);

        uint8_t mac[6];
        bool request_arp = false;
        if (!mac_ready) {
            spin_lock(&state_lock);
            mac_ready = arp_lookup(hop, mac, now, generation);
            if (!mac_ready)
                request_arp = arp_request_due(hop, now, generation);
            spin_unlock(&state_lock);
            if (request_arp)
                (void)send_arp(1, broadcast, hop, NULL, &config,
                               generation, false);
        }

        uint8_t frame[14 + 20 + 32];
        size_t bytes = 0;
        bool notify = false;
        bool path_valid = generation_valid(generation);
        spin_lock(&tcp_lock);
        if (sock->state == TCP_SYN_SENT && !sock->releasing) {
            if (!path_valid) {
                sock->failure_reason = NET_TCP_FAIL_LOCAL;
                sock->state = TCP_CLOSED;
                notify = true;
            } else if (mac_ready) {
                if (!sock->async_mac_ready) {
                    memcpy(sock->remote_mac, mac, 6);
                    sock->async_mac_ready = 1;
                }
                if (!last_syn || hpet_elapsed_ms(last_syn, now) >= rto) {
                    if (last_syn) {
                        tcp_rto_backoff(sock);
                        if (sock->rto_retries != UINT32_MAX)
                            sock->rto_retries++;
                        sock->syn_retransmitted = 1;
                    }
                    sock->syn_last_sent_at = now;
                    sock->rtt_sent_at = now;
                    bytes = tcp_frame(frame, sock, sock->snd_una,
                                      TCP_SYN, NULL, 0);
                }
            }
        }
        spin_unlock(&tcp_lock);
        if (bytes) {
            int result = send_data_frame(frame, bytes, generation);
            if (result < 0) {
                spin_lock(&tcp_lock);
                if (sock->state == TCP_SYN_SENT) {
                    sock->failure_reason = NET_TCP_FAIL_LOCAL;
                    sock->local_error = result;
                    sock->state = TCP_CLOSED;
                    notify = true;
                }
                spin_unlock(&tcp_lock);
            }
        }
        spin_lock(&tcp_lock);
        sock->tx_busy = 0;
        bool releasing = sock->releasing;
        spin_unlock(&tcp_lock);
        if ((releasing || notify) && tcp_event_ready)
            irq_event_signal(&tcp_event);
        if (notify) poll_notify();
        if (next_wait_ms > 100) next_wait_ms = 100;
    }
    return next_wait_ms;
}

void net_poll_thread(void)
{
    uint64_t last_traffic = 0;
    uint64_t seen = net_event_ready ? irq_event_sequence(&net_event) : 0;
    for (;;) {
        ipv4_frag_expire(fragment_generation_valid,
                         report_fragment_timeout);
        unsigned received = 0;
        for (net_device_t *dev = devices; dev; dev = dev->next)
            received += dev->poll(dev->context);
        if (active_device) drain_control_frames();
        tcp_drain_accepted();
        tcp_flush_receive_windows();
        uint32_t next_syn_ms = tcp_retransmit_passive_syns();
        uint32_t async_wait_ms = tcp_drive_async_connects();
        if (async_wait_ms < next_syn_ms) next_syn_ms = async_wait_ms;
        bool polling = false;
        for (net_device_t *dev = devices; dev; dev = dev->next) {
            int link = dev->link_up(dev->context) != 0;
            if (!dev->irq_driven) polling = true;
            net_if_state_t *iface = &ifaces[dev->ifindex - 1];
            spin_lock(&state_lock);
            int previous = iface->previous_link;
            uint32_t old_generation = iface->generation;
            iface->previous_link = link;
            iface->link_state = link;
            if (previous >= 0 && previous != link) {
                iface->generation++;
                for (unsigned i = 0; i < ARP_CACHE_ENTRIES; i++)
                    if (arp_cache[i].ifindex == dev->ifindex)
                        memset(&arp_cache[i], 0, sizeof(arp_cache[i]));
                for (unsigned i = 0; i < REDIRECT_ROUTES; i++)
                    if (redirect_routes[i].generation == old_generation)
                        redirect_routes[i].destination = 0;
            }
            spin_unlock(&state_lock);
            if (previous >= 0 && previous != link)
                ipv4_frag_clear_generation(old_generation);
        }
        if (received) last_traffic = hpet_counter_now();
        if (active_device && !polling) {
            uint64_t deadline = next_syn_ms == UINT32_MAX ? UINT64_MAX :
                                hpet_time_ns() +
                                (uint64_t)next_syn_ms * 1000000ULL;
            (void)irq_event_wait_until(&net_event, &seen, deadline);
            continue;
        }
        /* Once a flow starts, drain ACKs promptly without monopolizing a
         * CPU. Return to the slower idle cadence after traffic stops. */
        if (active_device && last_traffic &&
            hpet_elapsed_ms(last_traffic, hpet_counter_now()) < 50) {
            sys_yield();
            continue;
        }
        uint64_t started = hpet_counter_now();
        unsigned interval = active_device ? 5 : 100;
        while (hpet_elapsed_ms(started, hpet_counter_now()) < interval)
            sys_yield();
    }
}

void net_irq_notify(void)
{
    if (net_event_ready)
        irq_event_signal_irq(&net_event);
}

int net_ping(uint32_t destination, uint32_t timeout_ms)
{
    if (!timeout_ms) return OS_ERR_INVALID;
    if (!active_device) return OS_ERR_UNAVAILABLE;
    route_choice_t route;
    if (route_lookup(destination, 0, 0, &route))
        return OS_ERR_NET_UNREACH;
    net_ipv4_config_t config = route.source;
    uint32_t generation = route.generation;
    uint32_t hop = route.route.next_hop;
    uint8_t mac[6];
    uint8_t have_mac = 0;
    spin_lock(&state_lock);
    if (echo.active || !iface_from_generation(generation)) {
        int error = echo.active ? OS_ERR_BUSY : OS_ERR_AGAIN;
        spin_unlock(&state_lock);
        return error;
    }
    echo.active = 1;
    echo.answered = 0;
    echo.error = 0;
    echo.destination = destination;
    echo.generation = generation;
    echo.identifier = next_identifier++;
    have_mac = arp_lookup(hop, mac, hpet_counter_now(), generation);
    spin_unlock(&state_lock);

    uint64_t started = hpet_counter_now();
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    int arp_error = 0;
    for (unsigned attempt = 0; !have_mac && attempt < 3; attempt++) {
        spin_lock(&state_lock);
        bool request = arp_request_due(hop, hpet_counter_now(), generation);
        spin_unlock(&state_lock);
        if (request) {
            arp_error = send_arp(1, broadcast, hop, NULL, &config,
                                 generation, false);
            if (arp_error < 0) break;
        }
        uint64_t retry = hpet_counter_now();
        while (hpet_elapsed_ms(retry, hpet_counter_now()) < 333 &&
               (timeout_ms == NET_TIMEOUT_INFINITE ||
                hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms)) {
            sys_yield();
            spin_lock(&state_lock);
            have_mac = arp_lookup(hop, mac, hpet_counter_now(), generation);
            spin_unlock(&state_lock);
            if (have_mac) break;
        }
    }
    int result = arp_error < 0 ? arp_error : NET_ERR_TIMEOUT;
    if (have_mac && generation_valid(generation) &&
        (timeout_ms == NET_TIMEOUT_INFINITE ||
         hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms)) {
        uint8_t frame[14 + 20 + 16] = {0};
        ethernet_header(frame, mac, ETH_IPV4, generation);
        uint8_t *ip = frame + 14;
        ip[0] = 0x45;
        put16(ip + 2, 36);
        put16(ip + 6, 0x4000);
        ip[8] = 64;
        ip[9] = IP_ICMP;
        put32(ip + 12, config.address);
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
        result = send_data_frame(frame, sizeof(frame), generation);
        if (result == 0) {
            result = NET_PING_ERR_NO_REPLY;
            while (timeout_ms == NET_TIMEOUT_INFINITE ||
                   hpet_elapsed_ms(started, hpet_counter_now()) < timeout_ms) {
                sys_yield();
                spin_lock(&state_lock);
                if (!iface_from_generation(generation)) {
                    result = OS_ERR_AGAIN;
                    spin_unlock(&state_lock);
                    break;
                }
                if (echo.answered) {
                    result = (int)hpet_elapsed_ms(echo.sent_ticks,
                                                  echo.reply_ticks);
                } else if (echo.error) {
                    result = NET_ERR_ICMP;
                }
                spin_unlock(&state_lock);
                if (result >= 0 || result == NET_ERR_ICMP) break;
            }
        }
    }
    spin_lock(&state_lock);
    echo.active = 0;
    spin_unlock(&state_lock);
    return result;
}

int net_get_error(int fd, net_icmp_error_t *user_error)
{
    pcb_t *task = get_current();
    if (!user_buffer_accessible(task->cr3, user_error,
                                sizeof(*user_error), true))
        return OS_ERR_BAD_ADDRESS;
    if (fd == -1) {
        if (!task->last_connect_error_valid) return 0;
        return copy_to_user(user_error, &task->last_connect_error,
                            sizeof(*user_error)) < 0 ? OS_ERR_BAD_ADDRESS : 1;
    }
    if (fd < 0 || fd >= NR_OPEN_DEFAULT || !task->fds[fd].file)
        return OS_ERR_BAD_FD;
    net_icmp_error_t error;
    bool valid = false;
    if (udp_fd_socket(fd)) {
        udp_socket_t *sock = udp_fd_socket(fd);
        spin_lock(&udp_lock);
        valid = sock->error_valid;
        if (valid) error = sock->last_error;
        spin_unlock(&udp_lock);
    } else if (tcp_fd_socket(fd)) {
        tcp_socket_t *sock = tcp_fd_socket(fd);
        spin_lock(&tcp_lock);
        valid = sock->error_valid;
        if (valid) error = sock->last_error;
        spin_unlock(&tcp_lock);
    } else {
        return OS_ERR_INVALID;
    }
    if (!valid) return 0;
    return copy_to_user(user_error, &error, sizeof(error)) < 0 ?
           OS_ERR_BAD_ADDRESS : 1;
}

static posix_socket_t *socket_context(int fd)
{
    pcb_t *task = get_current();
    if (fd < 0 || fd >= NR_OPEN_DEFAULT) return NULL;
    file_t *file = task->fds[fd].file;
    return file && file->file_ops == &posix_socket_ops ?
           file->private_data : NULL;
}

static void socket_address(os_sockaddr_in_t *out, uint32_t ip, uint16_t port)
{
    memset(out, 0, sizeof(*out));
    out->family = OS_AF_INET;
    put16((uint8_t *)&out->port, port);
    put32((uint8_t *)&out->address, ip);
}

static int socket_input_address(const os_sockaddr_in_t *user, uint32_t length,
                                udp_peer_t *peer)
{
    if (length < sizeof(*user)) return OS_ERR_INVALID;
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), false))
        return OS_ERR_BAD_ADDRESS;
    os_sockaddr_in_t address = *user;
    if (address.family != OS_AF_INET) return OS_ERR_AF_UNSUPPORTED;
    *peer = (udp_peer_t){.ip = be32((const uint8_t *)&address.address),
                         .port = be16((const uint8_t *)&address.port)};
    return 0;
}

static int socket_output_address(os_sockaddr_in_t *user, uint32_t *user_length,
                                 uint32_t ip, uint16_t port)
{
    pcb_t *task = get_current();
    if (!user_buffer_accessible(task->cr3, user_length,
                                sizeof(*user_length), true))
        return OS_ERR_BAD_ADDRESS;
    uint32_t copy = *user_length < sizeof(*user) ? *user_length : sizeof(*user);
    if (copy && !user_buffer_accessible(task->cr3, user, copy, true))
        return OS_ERR_BAD_ADDRESS;
    os_sockaddr_in_t address;
    socket_address(&address, ip, port);
    if (copy && copy_to_user(user, &address, copy) < 0)
        return OS_ERR_BAD_ADDRESS;
    uint32_t actual = sizeof(address);
    if (copy_to_user(user_length, &actual, sizeof(actual)) < 0)
        return OS_ERR_BAD_ADDRESS;
    return 0;
}

static int socket_adopt(posix_socket_t *socket, int native_fd)
{
    pcb_t *task = get_current();
    if (native_fd < 0 || native_fd >= NR_OPEN_DEFAULT ||
        !task->fds[native_fd].file) return OS_ERR_BAD_FD;
    file_t *native = task->fds[native_fd].file;
    socket->native = native->private_data;
    task->fds[native_fd].file = NULL;
    task->fds[native_fd].flags = 0;
    kfree(native);
    return 0;
}

static int socket_release(UNUSED inode_t *inode, file_t *file)
{
    posix_socket_t *socket = file->private_data;
    if (socket->type == OS_SOCK_STREAM)
        tcp_bound_remove(socket);
    if (socket->native) {
        file_t native = {.private_data = socket->native};
        if (socket->type == OS_SOCK_STREAM) {
            tcp_socket_t *tcp = socket->native;
            spin_lock(&tcp_lock);
            bool connected = tcp->state == TCP_ESTABLISHED ||
                             tcp->state == TCP_CLOSE_WAIT ||
                             tcp->state == TCP_FIN_WAIT;
            spin_unlock(&tcp_lock);
            if (connected)
                (void)tcp_shutdown_write_sock(tcp, 3000);
            (void)tcp_release(NULL, &native);
        } else
            (void)udp_release(NULL, &native);
    }
    kfree(socket);
    poll_notify();
    return 0;
}

static unsigned socket_poll(file_t *file)
{
    posix_socket_t *socket = file->private_data;
    if (!socket->native)
        return socket->type == OS_SOCK_DGRAM ? OS_POLLOUT : 0;
    file_t native = {.private_data = socket->native};
    return socket->type == OS_SOCK_STREAM ? tcp_poll(&native) :
                                           udp_poll(&native);
}

static int socket_file_fd(file_t *file)
{
    pcb_t *task = get_current();
    for (int fd = 0; fd < NR_OPEN_DEFAULT; fd++)
        if (task->fds[fd].file == file) return fd;
    return -1;
}

static ssize_t socket_read(file_t *file, char *buf, size_t len,
                           UNUSED int64_t *pos)
{
    int fd = socket_file_fd(file);
    if (fd < 0) return OS_ERR_BAD_FD;
    return socket_recvfrom_buffer(fd, buf, len, 0, NULL, NULL, false);
}

static ssize_t socket_write(file_t *file, const char *buf, size_t len,
                            UNUSED int64_t *pos)
{
    int fd = socket_file_fd(file);
    if (fd < 0) return OS_ERR_BAD_FD;
    return net_socket_sendto(fd, buf, len, 0, NULL, 0);
}

static file_operations_t posix_socket_ops = {
    .release = socket_release, .read = socket_read,
    .write = socket_write, .poll = socket_poll,
};

int net_socket_open(int domain, int type, int protocol)
{
    if (domain != OS_AF_INET) return OS_ERR_AF_UNSUPPORTED;
    if ((type != OS_SOCK_STREAM && type != OS_SOCK_DGRAM) ||
        (protocol && protocol != (type == OS_SOCK_STREAM ?
                                  OS_IPPROTO_TCP : OS_IPPROTO_UDP)))
        return OS_ERR_UNSUPPORTED;
    pcb_t *task = get_current();
    int fd = -1;
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
        if (!task->fds[i].file) { fd = i; break; }
    if (fd < 0) return OS_ERR_TOO_MANY_FILES;
    file_t *file = kmalloc(sizeof(*file));
    posix_socket_t *socket = kmalloc(sizeof(*socket));
    if (!file || !socket) {
        if (file) kfree(file);
        if (socket) kfree(socket);
        return OS_ERR_NO_MEMORY;
    }
    memset(file, 0, sizeof(*file));
    memset(socket, 0, sizeof(*socket));
    socket->type = type;
    socket->recv_ms = socket->send_ms = NET_TIMEOUT_INFINITE;
    file->file_ops = &posix_socket_ops;
    file->private_data = socket;
    file->flags = O_RDWR;
    atomic_set(&file->refcount, 1);
    mutex_init(&file->lock);
    task->fds[fd].file = file;
    task->fds[fd].flags = 0;
    return fd;
}

static int socket_udp_attach(posix_socket_t *socket)
{
    if (socket->native) return 0;
    uint32_t ifindex = 0;
    if (socket->local_address) {
        for (unsigned i = 1; i <= device_count; i++)
            if (address_owned(i, socket->local_address)) {
                ifindex = i;
                break;
            }
        if (!ifindex) return OS_ERR_INVALID;
    }
    int result = net_udp_open_bound(socket->local_port,
                    socket->reuse && socket->local_port ? UDP_OPEN_REUSE : 0,
                    ifindex, socket->local_address);
    if (result < 0) return result;
    return socket_adopt(socket, result);
}

int net_socket_bind(int fd, const os_sockaddr_in_t *address, uint32_t length)
{
    posix_socket_t *socket = socket_context(fd);
    if (!socket || socket->native || socket->bound)
        return OS_ERR_INVALID;
    udp_peer_t local;
    int result = socket_input_address(address, length, &local);
    if (result < 0) return result;
    socket->local_address = local.ip;
    socket->local_port = local.port;
    if (socket->type == OS_SOCK_DGRAM) {
        result = socket_udp_attach(socket);
        if (result < 0) {
            socket->local_address = 0;
            socket->local_port = 0;
        }
    } else if (local.ip) {
        bool found = false;
        for (unsigned i = 1; i <= device_count; i++)
            if (address_owned(i, local.ip)) found = true;
        if (!found) result = OS_ERR_INVALID;
    }
    if (!result && socket->type == OS_SOCK_STREAM && local.port) {
        spin_lock(&tcp_lock);
        int slot = -1;
        bool conflict = tcp_bound_conflict(local.port, local.ip, socket);
        for (unsigned i = 0; i < TCP_SOCKETS_MAX; i++) {
            if (!tcp_bound[i] && slot < 0) slot = i;
            tcp_socket_t *tcp = tcp_sockets[i];
            if (tcp && tcp->local_port == local.port &&
                (!local.ip || !tcp->local_ip || tcp->local_ip == local.ip))
                conflict = true;
        }
        if (conflict) result = OS_ERR_ADDR_IN_USE;
        else if (slot < 0) result = OS_ERR_TOO_MANY_FILES;
        else tcp_bound[slot] = socket;
        spin_unlock(&tcp_lock);
    }
    if (result < 0) {
        socket->local_address = 0;
        socket->local_port = 0;
    } else socket->bound = 1;
    return result;
}

int net_socket_listen(int fd, int backlog)
{
    posix_socket_t *socket = socket_context(fd);
    if (!socket || socket->type != OS_SOCK_STREAM || socket->native ||
        backlog < 0) return OS_ERR_INVALID;
    uint16_t port = socket->local_port;
    int result = OS_ERR_ADDR_IN_USE;
    for (unsigned attempt = 0; attempt < (port ? 1U : 128U); attempt++) {
        if (!port) {
            spin_lock(&tcp_lock);
            uint16_t candidate = next_tcp_port++;
            if (next_tcp_port < 49152) next_tcp_port = 49152;
            spin_unlock(&tcp_lock);
            port = candidate;
        }
        result = tcp_listen_bound_impl(port, socket->local_address, socket);
        if (result >= 0) break;
        if (socket->local_port || result != OS_ERR_ADDR_IN_USE) return result;
        port = 0;
    }
    if (result < 0) return result;
    socket->local_port = port;
    tcp_bound_remove(socket);
    return socket_adopt(socket, result);
}

int net_socket_connect(int fd, const os_sockaddr_in_t *address, uint32_t length)
{
    posix_socket_t *socket = socket_context(fd);
    if (!socket) return OS_ERR_BAD_FD;
    udp_peer_t peer;
    int result = socket_input_address(address, length, &peer);
    if (result < 0) return result;
    if (!peer.port) return OS_ERR_INVALID;
    if (socket->type == OS_SOCK_DGRAM) {
        result = socket_udp_attach(socket);
        if (!result) socket->peer = peer;
        return result;
    }
    if (socket->native) {
        tcp_socket_t *tcp = socket->native;
        spin_lock(&tcp_lock);
        int result = tcp->state == TCP_SYN_SENT ? OS_ERR_ALREADY :
                     tcp->state == TCP_ESTABLISHED ? 0 :
                     tcp->state == TCP_CLOSED ? tcp_closed_error(tcp) :
                     OS_ERR_EXISTS;
        spin_unlock(&tcp_lock);
        return result;
    }
    file_t *file = get_current()->fds[fd].file;
    if (file->flags & O_NONBLOCK) {
        tcp_socket_t *tcp;
        result = tcp_start_async(peer, socket->local_address,
                                 socket->local_port, &tcp, socket);
        if (result < 0) return result;
        socket->native = tcp;
        tcp_bound_remove(socket);
        socket->peer = peer;
        if (socket->nodelay) tcp->no_delay = 1;
        return OS_ERR_IN_PROGRESS;
    }
    result = tcp_connect_peer(peer, socket->local_address,
                              socket->local_port, socket->send_ms, socket);
    if (result < 0) return result;
    int adopted = socket_adopt(socket, result);
    if (adopted < 0) return adopted;
    tcp_bound_remove(socket);
    socket->peer = peer;
    if (socket->nodelay) (void)net_tcp_set_nodelay(fd, 1);
    return 0;
}

int net_socket_accept(int fd, os_sockaddr_in_t *address, uint32_t *length)
{
    if ((address == NULL) != (length == NULL)) return OS_ERR_INVALID;
    if (length) {
        pcb_t *task = get_current();
        if (!user_buffer_accessible(task->cr3, length, sizeof(*length), true) ||
            (*length && !user_buffer_accessible(task->cr3, address,
                *length < sizeof(*address) ? *length : sizeof(*address), true)))
            return OS_ERR_BAD_ADDRESS;
    }
    tcp_socket_t *listener = tcp_fd_socket(fd);
    if (!listener) return OS_ERR_BAD_FD;
    file_t *file = get_current()->fds[fd].file;
    bool nonblock = file->flags & O_NONBLOCK;
    if (nonblock && !(file->file_ops->poll(file) & OS_POLLIN))
        return OS_ERR_AGAIN;
    udp_peer_t peer;
    int result = tcp_accept_peer(fd, &peer, nonblock ? 1 :
                                 socket_context(fd) ?
                                 socket_context(fd)->recv_ms :
                                 NET_TIMEOUT_INFINITE);
    if (result == OS_ERR_TIMEOUT) return OS_ERR_AGAIN;
    if (result < 0) return result;
    posix_socket_t *child = kmalloc(sizeof(*child));
    if (!child) {
        (void)sys_close(result);
        return OS_ERR_NO_MEMORY;
    }
    memset(child, 0, sizeof(*child));
    child->type = OS_SOCK_STREAM;
    child->peer = peer;
    posix_socket_t *parent = socket_context(fd);
    child->recv_ms = parent ? parent->recv_ms : NET_TIMEOUT_INFINITE;
    child->send_ms = parent ? parent->send_ms : NET_TIMEOUT_INFINITE;
    file_t *accepted_file = get_current()->fds[result].file;
    child->native = accepted_file->private_data;
    accepted_file->private_data = child;
    accepted_file->file_ops = &posix_socket_ops;
    if (length && socket_output_address(address, length, peer.ip, peer.port) < 0) {
        (void)sys_close(result);
        return OS_ERR_BAD_ADDRESS;
    }
    return result;
}

int net_socket_sendto(int fd, const void *data, size_t size, int flags,
                      const os_sockaddr_in_t *address, uint32_t length)
{
    if (flags) return OS_ERR_UNSUPPORTED;
    posix_socket_t *socket = socket_context(fd);
    file_t *file = fd >= 0 && fd < NR_OPEN_DEFAULT ?
                   get_current()->fds[fd].file : NULL;
    if (!file) return OS_ERR_BAD_FD;
    if (tcp_fd_socket(fd)) {
        if (address) return OS_ERR_INVALID;
        if (!size) return 0;
        uint32_t timeout = socket ? socket->send_ms :
                           ((tcp_socket_t *)file->private_data)->posix_send_ms;
        if (!timeout) timeout = NET_TIMEOUT_INFINITE;
        if (file->flags & O_NONBLOCK) {
            if (!(file->file_ops->poll(file) & OS_POLLOUT)) return OS_ERR_AGAIN;
            timeout = 1;
        }
        if (size > TCP_SEND_MAX) size = TCP_SEND_MAX;
        int result = net_tcp_send(fd, data, size, timeout);
        return result == OS_ERR_TIMEOUT ? OS_ERR_AGAIN : result;
    }
    if (!socket || socket->type != OS_SOCK_DGRAM) return OS_ERR_BAD_FD;
    udp_peer_t peer = socket->peer;
    if (address) {
        int result = socket_input_address(address, length, &peer);
        if (result < 0) return result;
    }
    if (!peer.port) return OS_ERR_INVALID;
    int result = socket_udp_attach(socket);
    if (result < 0) return result;
    uint32_t timeout = file->flags & O_NONBLOCK ? 1 : socket->send_ms;
    result = udp_sendto_peer(fd, peer, data, size, timeout);
    return result == OS_ERR_TIMEOUT ? OS_ERR_AGAIN : result;
}

static int socket_recvfrom_buffer(int fd, void *data, size_t size, int flags,
                                  os_sockaddr_in_t *address, uint32_t *length,
                                  bool user_data)
{
    if (flags || (address == NULL) != (length == NULL))
        return OS_ERR_INVALID;
    if (length) {
        pcb_t *task = get_current();
        if (!user_buffer_accessible(task->cr3, length, sizeof(*length), true) ||
            (*length && !user_buffer_accessible(task->cr3, address,
                *length < sizeof(*address) ? *length : sizeof(*address), true)))
            return OS_ERR_BAD_ADDRESS;
    }
    posix_socket_t *socket = socket_context(fd);
    file_t *file = fd >= 0 && fd < NR_OPEN_DEFAULT ?
                   get_current()->fds[fd].file : NULL;
    if (!file) return OS_ERR_BAD_FD;
    if (!size) return 0;
    tcp_socket_t *tcp = tcp_fd_socket(fd);
    if (tcp) {
        uint32_t timeout = socket ? socket->recv_ms : tcp->posix_recv_ms;
        if (!timeout) timeout = NET_TIMEOUT_INFINITE;
        if (file->flags & O_NONBLOCK) timeout = 0;
        if (size > TCP_RECV_MAX) size = TCP_RECV_MAX;
        int result = tcp_recv_buffer(fd, data, size, timeout, user_data);
        if (result == OS_ERR_TIMEOUT) return OS_ERR_AGAIN;
        if (result >= 0 && length)
            (void)net_socket_name(fd, address, length, 1);
        return result;
    }
    if (!socket || socket->type != OS_SOCK_DGRAM) return OS_ERR_BAD_FD;
    int result = socket_udp_attach(socket);
    if (result < 0) return result;
    uint32_t total_timeout = socket->recv_ms;
    if (file->flags & O_NONBLOCK) total_timeout = 0;
    uint32_t timeout = total_timeout;
    if (size > UDP_RECV_MAX) size = UDP_RECV_MAX;
    udp_peer_t peer;
    uint64_t started = hpet_counter_now();
    for (;;) {
        result = udp_recvfrom_peer(fd, &peer, data, size, timeout, user_data);
        if (result < 0) break;
        if (!socket->peer.port ||
            (peer.ip == socket->peer.ip && peer.port == socket->peer.port))
            break;
        if (total_timeout != NET_TIMEOUT_INFINITE) {
            uint64_t elapsed = hpet_elapsed_ms(started, hpet_counter_now());
            timeout = elapsed >= total_timeout ? 0 :
                      total_timeout - (uint32_t)elapsed;
        }
    }
    if (result == OS_ERR_TIMEOUT) return OS_ERR_AGAIN;
    if (result >= 0 && length)
        (void)socket_output_address(address, length, peer.ip, peer.port);
    return result;
}

int net_socket_recvfrom(int fd, void *data, size_t size, int flags,
                        os_sockaddr_in_t *address, uint32_t *length)
{
    return socket_recvfrom_buffer(fd, data, size, flags, address, length, true);
}

int net_socket_shutdown(int fd, int how)
{
    tcp_socket_t *sock = tcp_fd_socket(fd);
    if (!sock || how < OS_SHUT_RD || how > OS_SHUT_RDWR)
        return OS_ERR_INVALID;
    if (how == OS_SHUT_RD || how == OS_SHUT_RDWR) {
        spin_lock(&tcp_lock);
        sock->posix_read_closed = 1;
        spin_unlock(&tcp_lock);
        poll_notify();
    }
    if (how == OS_SHUT_WR || how == OS_SHUT_RDWR)
        return net_tcp_shutdown_write(fd, NET_TIMEOUT_INFINITE);
    return 0;
}

int net_socket_name(int fd, os_sockaddr_in_t *address, uint32_t *length,
                    int peer)
{
    posix_socket_t *socket = socket_context(fd);
    uint32_t ip = 0;
    uint16_t port = 0;
    tcp_socket_t *tcp = tcp_fd_socket(fd);
    if (tcp) {
        spin_lock(&tcp_lock);
        bool pending = tcp->state == TCP_SYN_SENT;
        if (peer) { ip = tcp->remote_ip; port = tcp->remote_port; }
        else { ip = tcp->local_ip; port = tcp->local_port; }
        spin_unlock(&tcp_lock);
        if (peer && (!port || pending)) return OS_ERR_INVALID;
    } else if (socket) {
        if (socket->type != OS_SOCK_DGRAM && peer)
            return OS_ERR_INVALID;
        if (peer) {
            ip = socket->peer.ip;
            port = socket->peer.port;
            if (!port) return OS_ERR_INVALID;
        } else if (socket->native) {
            udp_socket_t *udp = socket->native;
            spin_lock(&udp_lock);
            ip = udp->bound_address;
            port = udp->port;
            spin_unlock(&udp_lock);
        } else {
            ip = socket->local_address;
            port = socket->local_port;
        }
    } else return OS_ERR_BAD_FD;
    return socket_output_address(address, length, ip, port);
}

static int socket_timeval_ms(const os_timeval_t *value, uint32_t *out)
{
    if (value->sec < 0 || value->usec < 0 || value->usec >= 1000000)
        return OS_ERR_INVALID;
    if (!value->sec && !value->usec) {
        *out = NET_TIMEOUT_INFINITE;
        return 0;
    }
    if ((uint64_t)value->sec > (UINT32_MAX - 1U) / 1000U)
        return OS_ERR_INVALID;
    uint64_t ms = (uint64_t)value->sec * 1000U +
                  ((uint64_t)value->usec + 999U) / 1000U;
    if (ms >= UINT32_MAX) return OS_ERR_INVALID;
    *out = (uint32_t)ms;
    return 0;
}

int net_socket_option(int fd, int level, int option, void *value,
                      uint32_t *length, int set)
{
    pcb_t *task = get_current();
    posix_socket_t *socket = socket_context(fd);
    tcp_socket_t *tcp = tcp_fd_socket(fd);
    if (!socket && !tcp) return OS_ERR_BAD_FD;
    if (!user_buffer_accessible(task->cr3, length, sizeof(*length), !set))
        return OS_ERR_BAD_ADDRESS;
    bool timeout_option = level == OS_SOL_SOCKET &&
        (option == OS_SO_RCVTIMEO || option == OS_SO_SNDTIMEO);
    uint32_t size = timeout_option ? sizeof(os_timeval_t) : sizeof(int);
    if (*length < size ||
        !user_buffer_accessible(task->cr3, value, size, !set))
        return OS_ERR_BAD_ADDRESS;
    if (timeout_option) {
        uint32_t ms;
        if (set) {
            int result = socket_timeval_ms(value, &ms);
            if (result < 0) return result;
            if (socket) {
                if (option == OS_SO_RCVTIMEO) socket->recv_ms = ms;
                else socket->send_ms = ms;
            } else if (option == OS_SO_RCVTIMEO) tcp->posix_recv_ms = ms;
            else tcp->posix_send_ms = ms;
        } else {
            ms = socket ? (option == OS_SO_RCVTIMEO ? socket->recv_ms :
                          socket->send_ms) :
                          (option == OS_SO_RCVTIMEO ? tcp->posix_recv_ms :
                           tcp->posix_send_ms);
            os_timeval_t out = ms == NET_TIMEOUT_INFINITE || !ms ?
                                 (os_timeval_t){0, 0} :
                                 (os_timeval_t){ms / 1000U,
                                                 (ms % 1000U) * 1000U};
            uint32_t actual = sizeof(out);
            if (copy_to_user(value, &out, sizeof(out)) < 0 ||
                copy_to_user(length, &actual, sizeof(actual)) < 0)
                return OS_ERR_BAD_ADDRESS;
        }
        return 0;
    }
    int number = set ? *(int *)value : 0;
    if (level == OS_SOL_SOCKET && option == OS_SO_REUSEADDR) {
        if (!socket) return OS_ERR_INVALID;
        if (set) socket->reuse = number != 0;
        else number = socket->reuse;
    } else if (level == OS_SOL_SOCKET && option == OS_SO_ERROR && !set) {
        if (tcp) {
            spin_lock(&tcp_lock);
            if (tcp->state == TCP_CLOSED && !tcp->posix_error_taken &&
                (tcp->reset || tcp->icmp_hard || tcp->failure_reason)) {
                number = tcp_closed_error(tcp);
                tcp->posix_error_taken = 1;
            } else number = 0;
            spin_unlock(&tcp_lock);
        }
    } else if (level == OS_IPPROTO_TCP_LEVEL &&
               option == OS_TCP_NODELAY &&
               (tcp || (socket && socket->type == OS_SOCK_STREAM))) {
        if (set) {
            if (socket) socket->nodelay = number != 0;
            if (tcp) {
                int result = net_tcp_set_nodelay(fd, number != 0);
                if (result < 0) return result;
            }
        } else number = tcp ? tcp->no_delay : socket->nodelay;
    } else return OS_ERR_UNSUPPORTED;
    if (!set) {
        uint32_t actual = sizeof(number);
        if (copy_to_user(value, &number, sizeof(number)) < 0 ||
            copy_to_user(length, &actual, sizeof(actual)) < 0)
            return OS_ERR_BAD_ADDRESS;
    }
    return 0;
}
