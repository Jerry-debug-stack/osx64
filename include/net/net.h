#ifndef OS_NET_H
#define OS_NET_H

#include <stdint.h>
#include <stddef.h>
#include "unet.h"
#include "usocket.h"

#define NET_ETH_FRAME_MAX 1514

/* The driver owns its DMA buffers. send() copies a complete Ethernet frame;
 * a negative return means no frame was queued, so a caller may retry. */
typedef struct net_device {
    struct net_device *next;
    uint32_t ifindex;
    uint8_t mac[6];
    void *context;
    int (*send)(void *context, const uint8_t *frame, size_t length);
    /* Number of RX descriptors retired by the thread. */
    unsigned (*poll)(void *context);
    int (*link_up)(void *context);
    uint8_t irq_driven;
} net_device_t;

/* Zero address/mask/gateway leaves the NIC available for later DHCP. */
int net_configure(uint32_t ip, uint32_t mask, uint32_t gateway);
int net_is_configured(void);
int net_register_device(net_device_t *device);
void net_receive(net_device_t *device, const uint8_t *frame, size_t length);
void net_poll_thread(void);
/* Called only by a NIC hard IRQ after its interrupt cause was acknowledged. */
void net_irq_notify(void);
/* IPv4 addresses are packed in network byte order (a.b.c.d => a<<24|...). */
int net_ping(uint32_t destination, uint32_t timeout_ms);
/* The UDP handle is an fd: close/dup/fork follow the usual fd lifetime. */
int net_udp_open(uint16_t port);
int net_udp_open_ex(uint16_t port, uint32_t flags);
int net_udp_sendto(int fd, const udp_peer_t *peer, const void *data, size_t length);
int net_udp_path_mtu(uint32_t destination);
int net_udp_recvfrom(int fd, udp_peer_t *peer, void *data, size_t capacity,
                     uint32_t timeout_ms);
/* UDP: last error returned by recvfrom. TCP: last matched ICMP error.
 * fd=-1: this task's last failed tcp_connect ICMP error.
 * Returns 1 if present, 0 if none, -1 for bad fd/pointer. */
int net_get_error(int fd, net_icmp_error_t *error);
/* One in-flight write per connection. A matched hard ICMP error during
 * connect returns NET_ERR_ICMP. Listen binds the configured local IPv4
 * address and keeps TCP_LISTEN_BACKLOG unaccepted handshakes/connections.
 * A SYN to an unopened port receives RST; a full listener drops it for
 * peer retry. */
int net_tcp_connect(const udp_peer_t *peer, uint32_t timeout_ms);
int net_tcp_listen(uint16_t port);
/* Per-connection data failure deadline. Zero disables the deadline; the
 * holder can still abort with close. Default is 120000 ms. */
int net_tcp_set_failure_timeout(int fd, uint32_t timeout_ms);
/* Disable or enable Nagle on one established connection. */
int net_tcp_set_nodelay(int fd, int enabled);
int net_tcp_get_status(int fd, net_tcp_status_t *status);
/* NET_ERR_TIMEOUT: timed out; NET_TCP_ERR_ACCEPT_RETRY: a pending peer
 * disappeared or socket capacity was exhausted; NET_ERR_FAILURE: invalid
 * listener, link, or configuration. */
int net_tcp_accept(int listen_fd, udp_peer_t *peer, uint32_t timeout_ms);
int net_tcp_send(int fd, const void *data, size_t length, uint32_t timeout_ms);
/* Mark all accepted bytes through this write as urgent in the TCP stream. */
int net_tcp_send_urgent(int fd, const void *data, size_t length,
                        uint32_t timeout_ms);
int net_tcp_recv(int fd, void *data, size_t capacity, uint32_t timeout_ms);
/* Send FIN without releasing the fd. The caller can still receive until
 * peer EOF, then close. -3 leaves the fd valid for a retry. */
int net_tcp_shutdown_write(int fd, uint32_t timeout_ms);
/* A successful active close retains a compact fd-less FIN-WAIT-2 record
 * until the peer FIN arrives or the 60-second bound expires. */
int net_tcp_close(int fd, uint32_t timeout_ms);
int net_get_info(net_interface_info_t *user_info);
int net_set_config(const net_ipv4_config_t *user_config);
int net_if_get(uint32_t ifindex, net_if_info_t *user_info);
int net_if_replace(uint32_t ifindex, const net_if_config_t *user_config);
int net_route_query(uint32_t destination, uint32_t local_address,
                    net_route_result_t *user_result);
int net_udp_open_bound(uint16_t port, uint32_t flags, uint32_t ifindex,
                       uint32_t local_address);
int net_tcp_connect_bound(const udp_peer_t *peer, uint32_t local_address,
                          uint32_t timeout_ms);
int net_tcp_listen_bound(uint16_t port, uint32_t local_address);
int net_probe_address_if(uint32_t ifindex, uint32_t address,
                         uint32_t netmask);
/* Return 0 if unused, 1 on an ARP conflict, negative on failure. */
int net_probe_address(uint32_t address, uint32_t netmask);

int net_socket_open(int domain, int type, int protocol);
int net_socket_bind(int fd, const os_sockaddr_in_t *address, uint32_t length);
int net_socket_listen(int fd, int backlog);
int net_socket_connect(int fd, const os_sockaddr_in_t *address, uint32_t length);
int net_socket_accept(int fd, os_sockaddr_in_t *address, uint32_t *length);
int net_socket_sendto(int fd, const void *data, size_t size, int flags,
                      const os_sockaddr_in_t *address, uint32_t length);
int net_socket_recvfrom(int fd, void *data, size_t size, int flags,
                        os_sockaddr_in_t *address, uint32_t *length);
int net_socket_shutdown(int fd, int how);
int net_socket_name(int fd, os_sockaddr_in_t *address, uint32_t *length,
                    int peer);
int net_socket_option(int fd, int level, int option, void *value,
                      uint32_t *length, int set);

#endif
