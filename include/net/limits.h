#ifndef OS_NET_LIMITS_H
#define OS_NET_LIMITS_H

#include "unet.h"

/* Kernel resource budgets. Keep these in one place so a larger build can
 * change capacity without changing the wire protocol or user ABI. */
#define UDP_SOCKETS_MAX 32
#define UDP_QUEUE_DEPTH 8
#define UDP_SENT_HISTORY 8
#define UDP_ERROR_QUEUE_DEPTH 4
#define UDP_PMTU_CACHE_ENTRIES 16
#define ARP_CACHE_ENTRIES 8
#define NET_INTERFACES_MAX NET_IF_COUNT_CAP
#define NET_ADDRESSES_PER_INTERFACE NET_IF_ADDRESS_CAP
#define NET_ROUTES_PER_INTERFACE NET_IF_ROUTE_CAP
#define REDIRECT_ROUTES 8
#define NET_CONTROL_QUEUE_DEPTH 32
#define TCP_SOCKETS_MAX 32
#define TCP_LISTEN_BACKLOG 16
#define TCP_TX_BUFFER_BYTES (16U * TCP_SEND_MAX)
/* One bit per retained byte for SACK and one for recovery retransmissions. */
#define TCP_TX_BITMAP_BYTES (TCP_TX_BUFFER_BYTES / 8U)
#define TCP_RECEIVE_BYTES 131072U
#define TCP_FIN_WAIT2_SLOTS 128
#define TCP_TIME_WAIT_SLOTS 512
/* Each reassembly slot is about 83 KiB. Eight concurrent datagrams use
 * about 650 KiB of static memory; excess new datagrams are dropped. */
#define IPV4_FRAG_SLOTS 8

#endif
