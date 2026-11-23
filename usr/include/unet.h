#ifndef OS_USER_NET_H
#define OS_USER_NET_H

#include <stdint.h>
#include <stddef.h>
#include "uerror.h"

/* IPv4 in host integer form: 192.168.77.1 is 0xc0a84d01. */
typedef struct udp_peer {
    uint32_t ip;
    uint16_t port;
    uint16_t reserved;
} udp_peer_t;

/* Network result names share the OS_ERR_* ABI. The aliases keep each
 * operation's intent visible at call sites. */
#define NET_ERR_FAILURE OS_ERR_UNCLASSIFIED
#define NET_UDP_ERR_TRUNCATED OS_ERR_TRUNCATED
#define NET_TCP_ERR_ACCEPT_RETRY OS_ERR_AGAIN
#define NET_ERR_TIMEOUT OS_ERR_TIMEOUT
/* All network timeout arguments are milliseconds. UINT32_MAX waits without
 * a caller deadline. A zero timeout polls udp_recvfrom/tcp_recv immediately,
 * but is invalid for ping/tcp_connect/tcp_accept/tcp_send. Zero on
 * tcp_shutdown_write/tcp_close reports TIMEOUT if a write is still active;
 * it does not suppress the FIN when the connection is ready. */
#define NET_TIMEOUT_INFINITE UINT32_MAX
/* Configurable TCP retransmission deadline: zero disables it. The SYN
 * retry ceiling still applies when connect uses NET_TIMEOUT_INFINITE. */
#define NET_TCP_FAILURE_TIMEOUT_MIN_MS 1000U
#define NET_TCP_FAILURE_TIMEOUT_DEFAULT_MS 120000U
#define NET_TCP_SYN_RETRY_CEILING_MS 180000U
/* All sockets sharing one UDP port must opt in. Broadcast datagrams go to
 * every matching socket; unicast flows choose one socket by peer hash.
 * IPv4 multicast is not yet supported. */
#define UDP_OPEN_REUSE 1U
/* ping has a distinct no-reply result. The send-failure alias remains for
 * callers that need to name generic I/O failure; current transmit paths
 * report UNAVAILABLE or AGAIN when the source is known. */
#define NET_PING_ERR_NO_REPLY OS_ERR_NO_REPLY
#define NET_PING_ERR_SEND OS_ERR_IO
#define NET_PING_ERR_UNAVAILABLE OS_ERR_UNAVAILABLE

/* A receive or connect call may return this after a matched ICMP error.
 * net_get_error(fd) supplies details for a live socket; use fd=-1 after a
 * failed tcp_connect, since that operation did not return a socket. */
#define NET_ERR_ICMP OS_ERR_ICMP
/* No bytes were accepted by the interrupted operation. */
#define NET_ERR_INTERRUPTED OS_ERR_INTERRUPTED

/* net_probe_address: zero is free, one is an ARP conflict. A probe already
 * running returns BUSY; other failures use NET_ERR_FAILURE. */
#define NET_PROBE_AVAILABLE 0
#define NET_PROBE_CONFLICT 1
#define NET_PROBE_BUSY OS_ERR_BUSY
typedef struct net_icmp_error {
    uint8_t type;
    uint8_t code;
    uint16_t next_hop_mtu; /* Set for ICMP Destination Unreachable code 4. */
    udp_peer_t peer;
} net_icmp_error_t;

/* R1 is reached on the third RTO retransmission of the same data.
 * warning_count remains available after ACK progress; current_retries
 * resets when the cumulative ACK moves forward. */
typedef struct net_tcp_status {
    uint32_t failure_timeout_ms;
    uint32_t current_retries;
    uint32_t warning_count;
    /* Observed at one instant under the TCP lock. Accepted bytes include
     * sent-but-unacknowledged and not-yet-sent data in the current write. */
    uint32_t accepted_pending_bytes;
    uint32_t unsent_bytes;
    /* Bytes from the next read position to the urgent boundary, including
     * bytes still in flight. Urgent data is delivered in-line by tcp_recv. */
    uint32_t urgent_bytes;
    uint8_t write_closed;
    uint8_t peer_eof;
    uint8_t connection_closed;
    uint8_t failure_reason;
    /* Last OS_ERR_* from a background data send; zero if none. A later peer
     * error can supersede failure_reason without erasing this observation.
     * OS_ERR_AGAIN here describes TX contention, not a retryable connection. */
    int32_t local_error;
} net_tcp_status_t;

#define NET_TCP_FAIL_NONE 0
#define NET_TCP_FAIL_RESET 1
#define NET_TCP_FAIL_ICMP 2
#define NET_TCP_FAIL_TIMEOUT 3
#define NET_TCP_FAIL_LOCAL 4

/* Only DHCP INIT broadcasts may request an unspecified IPv4 source. */
#define UDP_SEND_SOURCE_ZERO 1

typedef struct net_ipv4_config {
    uint32_t address;
    uint32_t netmask;
    uint32_t gateway;
    /* 0 means a static address; UINT32_MAX is an infinite DHCP lease. */
    uint32_t lease_seconds;
    uint32_t dns;
} net_ipv4_config_t;

typedef struct net_interface_info {
    net_ipv4_config_t ipv4;
    uint8_t mac[6];
    uint8_t link_up;
    uint8_t reserved;
    uint32_t lease_remaining_seconds;
} net_interface_info_t;

/* Bounded atomic configuration for one interface. ifindex starts at 1 and
 * remains stable until reboot; persistent policy should identify a NIC by
 * MAC rather than this boot-local index. Masks are contiguous IPv4 masks. */
#define NET_IF_COUNT_CAP 8
#define NET_IF_ADDRESS_CAP 8
#define NET_IF_ROUTE_CAP 24
typedef struct net_if_address {
    uint32_t address;
    uint32_t netmask;
    uint32_t lease_seconds;
} net_if_address_t;
typedef struct net_if_route {
    uint32_t network;
    uint32_t netmask;
    uint32_t gateway; /* Zero means directly connected. */
    uint32_t metric;
} net_if_route_t;
typedef struct net_if_config {
    uint32_t address_count;
    uint32_t route_count;
    uint32_t dns;
    uint32_t reserved;
    net_if_address_t addresses[NET_IF_ADDRESS_CAP];
    net_if_route_t routes[NET_IF_ROUTE_CAP];
} net_if_config_t;
typedef struct net_if_info {
    uint32_t ifindex;
    uint8_t mac[6];
    uint8_t link_up;
    uint8_t reserved;
    net_if_config_t config;
} net_if_info_t;
typedef struct net_route_result {
    uint32_t ifindex;
    uint32_t source;
    uint32_t next_hop;
    uint32_t gateway;
    uint32_t network;
    uint32_t netmask;
    uint32_t metric;
} net_route_result_t;

/* The largest UDP payload in a 65535-byte IPv4 packet is 65507 bytes.
 * Larger sends use IPv4 fragmentation on the local Ethernet link.
 * Applications should normally stay within one frame because losing any
 * fragment loses the whole datagram. Delivery is best effort; sendto can
 * fail after some fragments leave.
 * recvfrom discards a datagram larger than its buffer and returns
 * NET_UDP_ERR_TRUNCATED, but still fills the source peer. The data buffer
 * is left untouched. */
#define UDP_SEND_MAX 65507
#define UDP_SINGLE_FRAME_PAYLOAD_MAX 1472
/* Compatibility with callers that used this name for a one-frame buffer. */
#define UDP_PAYLOAD_MAX UDP_SINGLE_FRAME_PAYLOAD_MAX
#define UDP_RECV_MAX 65507

/* Estimated IPv4 packet MTU for a unicast destination, including its IP
 * header. udp_path_mtu() returns 1500 until a matching ICMP Fragmentation
 * Needed lowers it, then keeps the estimate for up to ten minutes. Subtract
 * 28 for the largest UDP payload that fits without IPv4 fragmentation.
 * The initial estimate does not guarantee delivery across a smaller path. */

/* TCP advertises an Ethernet-sized MSS. A write may keep multiple segments
 * in flight within the congestion and peer receive windows. TCP_SEND_MAX is
 * the size of one user write, not the size of one wire segment. */
#define TCP_MSS_MAX 1460
#define TCP_SEND_MAX 16384
#define TCP_RECV_MAX 4096

#endif
