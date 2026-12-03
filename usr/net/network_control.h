#ifndef OSX64_NETWORK_CONTROL_H
#define OSX64_NETWORK_CONTROL_H

#include <stddef.h>
#include "unet.h"

#define NET_RUN_DIR "/run/network"
#define NET_REQUESTS_DIR NET_RUN_DIR "/requests"
#define NET_RESPONSES_DIR NET_RUN_DIR "/responses"
#define NET_SESSION_FILE NET_RUN_DIR "/session"
#define NET_RESOLVER_FILE NET_RUN_DIR "/resolver"
#define NET_CONTROL_MAGIC 0x4e455431U

enum net_request_operation {
    NET_REQ_ADDR_ADD = 1,
    NET_REQ_ADDR_DEL,
    NET_REQ_ROUTE_ADD,
    NET_REQ_ROUTE_DEL,
    NET_REQ_DHCP_ON,
    NET_REQ_DHCP_OFF,
    NET_REQ_DHCP_LEASE,
    NET_REQ_DHCP_EXPIRE,
    NET_REQ_STATIC_SET,
    NET_REQ_CLEAR,
};

typedef struct net_request {
    uint32_t magic;
    uint32_t operation;
    uint32_t ifindex;
    uint32_t sender_pid;
    net_if_address_t address;
    net_if_route_t route;
    net_ipv4_config_t lease;
} net_request_t;

/* Requests are serialized into runtime files, so preserve this prefix. */
_Static_assert(offsetof(net_request_t, magic) == 0, "network request magic offset");
_Static_assert(offsetof(net_request_t, operation) == 4, "network request operation offset");
_Static_assert(offsetof(net_request_t, ifindex) == 8, "network request interface offset");

/* Manager replies with an OS_ERR_* value or zero. Requests are runtime only. */
int net_request_submit(net_request_t *request);

#endif
