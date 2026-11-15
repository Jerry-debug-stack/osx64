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

/* A datagram larger than capacity is discarded and recvfrom returns -2. */
#define UDP_PAYLOAD_MAX 1472

/* TCP advertises an Ethernet-sized MSS and sends at most eight segments
 * before waiting for their cumulative ACK. TCP_SEND_MAX is the size of one
 * user write, not the size of one wire segment. */
#define TCP_MSS_MAX 1460
#define TCP_SEND_MAX 16384
#define TCP_RECV_MAX 4096

#endif
