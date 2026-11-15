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

/* Current TCP sends one segment at a time and accepts one user read of at
 * most TCP_RECV_MAX bytes. A listener binds the configured IPv4 address,
 * has one unaccepted connection slot, and refuses excess SYNs. */
#define TCP_SEND_MAX 536
#define TCP_RECV_MAX 1460

#endif
