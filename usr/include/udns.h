#ifndef OS_USER_DNS_H
#define OS_USER_DNS_H

#include <stdint.h>
#include "uerror.h"

/* dns_resolve_ipv4 returns 0 on success and OS_ERR_* on failure. */
#define DNS_ERR_INVALID_INPUT OS_ERR_INVALID
#define DNS_ERR_NO_SERVER OS_ERR_DNS_NO_SERVER
#define DNS_ERR_NXDOMAIN OS_ERR_DNS_NXDOMAIN
#define DNS_ERR_TRUNCATED OS_ERR_TRUNCATED
#define DNS_ERR_UNRESOLVED OS_ERR_DNS_NO_ANSWER
#define DNS_ERR_BAD_RESPONSE OS_ERR_DNS_RESPONSE

int dns_parse_ipv4(const char *text, uint32_t *address);
/* Resolve an A record using the DNS server supplied by DHCP or netctl. */
int dns_resolve_ipv4(const char *name, uint32_t *address);
int dns_resolve_ipv4_at(const char *name, uint32_t server,
                        uint32_t *address);

#endif
