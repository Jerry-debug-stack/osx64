#ifndef OS_USER_DNS_H
#define OS_USER_DNS_H

#include <stdint.h>

/* dns_resolve_ipv4 returns 0 on success. These values are local to the DNS
 * library; they do not share the kernel network syscall error namespace. */
#define DNS_ERR_INVALID_INPUT -1
#define DNS_ERR_NO_SERVER -2
#define DNS_ERR_TRANSPORT -3
#define DNS_ERR_NXDOMAIN -4
#define DNS_ERR_TRUNCATED -5
#define DNS_ERR_UNRESOLVED -6
#define DNS_ERR_BAD_RESPONSE -7

int dns_parse_ipv4(const char *text, uint32_t *address);
/* Resolve an A record using the DNS server supplied by DHCP or netctl. */
int dns_resolve_ipv4(const char *name, uint32_t *address);
int dns_resolve_ipv4_at(const char *name, uint32_t server,
                        uint32_t *address);

#endif
