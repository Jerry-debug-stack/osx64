#ifndef OS_USER_NET_H
#define OS_USER_NET_H

#include <stdint.h>
#include <stddef.h>

/* IPv4 in host integer form: 192.168.77.1 is 0xc0a84d01. */
typedef struct udp_peer {
    uint32_t ip;
    uint16_t port;
    uint16_t reserved;
} udp_peer_t;

/* A receive or connect call may return this after a matched ICMP error.
 * net_get_error(fd) supplies details for a live socket; use fd=-1 after a
 * failed tcp_connect, since that operation did not return a socket. */
#define NET_ERR_ICMP -6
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

/* Sending stays within one Ethernet frame. A receive buffer may be larger
 * to accept IPv4 datagrams that a peer fragmented before transmission.
 * A datagram larger than capacity is discarded and recvfrom returns -2. */
#define UDP_SEND_MAX 1472
#define UDP_PAYLOAD_MAX UDP_SEND_MAX
#define UDP_RECV_MAX 65507

/* TCP advertises an Ethernet-sized MSS. A write may keep multiple segments
 * in flight within the congestion and peer receive windows. TCP_SEND_MAX is
 * the size of one user write, not the size of one wire segment. */
#define TCP_MSS_MAX 1460
#define TCP_SEND_MAX 16384
#define TCP_RECV_MAX 4096

#endif
