#ifndef OS_USER_DNS_H
#define OS_USER_DNS_H

#include <stdint.h>

int dns_parse_ipv4(const char *text, uint32_t *address);
/* Resolve an A record using the DNS server supplied by DHCP or netctl. */
int dns_resolve_ipv4(const char *name, uint32_t *address);
int dns_resolve_ipv4_at(const char *name, uint32_t server,
                        uint32_t *address);

#endif
