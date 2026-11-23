#ifndef OS_IPV4_FRAG_H
#define OS_IPV4_FRAG_H

#include <stddef.h>
#include <stdint.h>

typedef struct ipv4_reassembled {
    const uint8_t *frame;
    size_t length;
    unsigned slot;
} ipv4_reassembled_t;

/* Called only by the network RX thread. Returns 1 for a complete datagram,
 * 0 while waiting or after discarding a fragment. The returned frame remains
 * valid until ipv4_frag_release() is called on its slot. */
int ipv4_frag_push(const uint8_t *frame, size_t length, uint32_t generation,
                   ipv4_reassembled_t *result);
void ipv4_frag_release(unsigned slot);
void ipv4_frag_clear_generation(uint32_t generation);

typedef void (*ipv4_frag_timeout_fn)(const uint8_t *first_fragment,
                                      size_t quoted_ip_bytes,
                                      uint32_t generation);
void ipv4_frag_expire(int (*generation_valid)(uint32_t),
                      ipv4_frag_timeout_fn report);

#endif
