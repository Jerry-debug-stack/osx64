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

/* A datagram larger than capacity is discarded and recvfrom returns -2. */
#define UDP_PAYLOAD_MAX 1472

#endif
