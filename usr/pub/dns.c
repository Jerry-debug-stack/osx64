#include "sysapi.h"
#include "uconst.h"
#include "udns.h"
#include "ustring.h"
#include "mem.h"

#define DNS_PORT 53
#define DNS_PACKET_MAX 512
#define DNS_NAME_MAX 253
#define DNS_CNAME_LIMIT 4
#define DNS_TCP_TIMEOUT_MS 8000
#define DNS_PARSE_ALIAS 1
#define DNS_PARSE_IGNORED -8

static uint16_t get16(const uint8_t *data)
{
    return ((uint16_t)data[0] << 8) | data[1];
}

static uint32_t get32(const uint8_t *data)
{
    return ((uint32_t)get16(data) << 16) | get16(data + 2);
}

static void put16(uint8_t *data, uint16_t value)
{
    data[0] = value >> 8;
    data[1] = value;
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

int dns_parse_ipv4(const char *text, uint32_t *address)
{
    if (!text || !address)
        return -1;
    uint32_t octets[4] = {0};
    int part = 0, digits = 0;
    for (const char *at = text; *at; at++) {
        if (*at == '.') {
            if (!digits || part == 3)
                return -1;
            part++;
            digits = 0;
        } else if (*at >= '0' && *at <= '9') {
            if (++digits > 3)
                return -1;
            octets[part] = octets[part] * 10 + *at - '0';
            if (octets[part] > 255)
                return -1;
        } else
            return -1;
    }
    if (part != 3 || !digits || !octets[0] || octets[0] == 127 || octets[0] >= 224)
        return -1;
    *address = octets[0] << 24 | octets[1] << 16 | octets[2] << 8 | octets[3];
    return 0;
}

static int canonical_name(const char *input, char output[DNS_NAME_MAX + 1])
{
    if (!input)
        return -1;
    size_t length = strlen(input);
    if (length && input[length - 1] == '.')
        length--;
    if (!length || length > DNS_NAME_MAX)
        return -1;
    unsigned label = 0;
    for (size_t i = 0; i < length; i++) {
        char ch = lower(input[i]);
        if (ch == '.') {
            if (!label)
                return -1;
            label = 0;
        } else {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') ||
                ++label > 63)
                return -1;
        }
        output[i] = ch;
    }
    if (!label)
        return -1;
    output[length] = 0;
    return 0;
}

static int make_query(const char *name, uint16_t id, uint8_t packet[DNS_PACKET_MAX])
{
    memset(packet, 0, DNS_PACKET_MAX);
    put16(packet, id);
    put16(packet + 2, 0x0100); /* Recursion desired. */
    put16(packet + 4, 1);      /* One A/IN question. */
    size_t at = 12;
    const char *label = name;
    for (const char *p = name;; p++) {
        if (*p != '.' && *p)
            continue;
        size_t length = (size_t)(p - label);
        if (!length || length > 63 || at + length + 6 > DNS_PACKET_MAX)
            return -1;
        packet[at++] = length;
        memcpy(packet + at, label, length);
        at += length;
        if (!*p)
            break;
        label = p + 1;
    }
    packet[at++] = 0;
    put16(packet + at, 1);
    at += 2; /* A */
    put16(packet + at, 1);
    at += 2; /* IN */
    return (int)at;
}

/* Decode compressed names with bounded backward pointers and total length. */
static int read_name(const uint8_t *packet, size_t size, size_t *offset,
                     char name[DNS_NAME_MAX + 1])
{
    size_t cursor = *offset, output = 0;
    bool jumped = false;
    unsigned pointers = 0;
    for (;;) {
        if (cursor >= size)
            return -1;
        uint8_t label = packet[cursor++];
        if (!label) {
            if (!jumped)
                *offset = cursor;
            name[output] = 0;
            return 0;
        }
        if ((label & 0xc0) == 0xc0) {
            if (cursor >= size || ++pointers > 16)
                return -1;
            size_t target = ((size_t)(label & 0x3f) << 8) | packet[cursor];
            if (target >= cursor - 1)
                return -1;
            if (!jumped)
                *offset = cursor + 1;
            cursor = target;
            jumped = true;
            continue;
        }
        if (label & 0xc0 || label > 63 || cursor + label > size ||
            output + label + (output != 0) > DNS_NAME_MAX)
            return -1;
        if (output)
            name[output++] = '.';
        for (unsigned i = 0; i < label; i++) {
            char ch = lower((char)packet[cursor++]);
            if (ch < 33 || ch > 126)
                return -1;
            name[output++] = ch;
        }
    }
}

/* 0: A answer, DNS_PARSE_ALIAS: another query, DNS_PARSE_IGNORED: unrelated. */
static int parse_answer(const uint8_t *packet, size_t size, uint16_t id, const char *question,
                        uint32_t *address, char alias[DNS_NAME_MAX + 1])
{
    if (size < 12 || get16(packet) != id)
        return DNS_PARSE_IGNORED;
    uint16_t flags = get16(packet + 2);
    if (!(flags & 0x8000) || (flags & 0x7800) || get16(packet + 4) != 1)
        return DNS_PARSE_IGNORED;
    size_t answers = get16(packet + 6), at = 12;
    char name[DNS_NAME_MAX + 1];
    if (read_name(packet, size, &at, name) || strcmp(name, question) || at + 4 > size ||
        get16(packet + at) != 1 || get16(packet + at + 2) != 1)
        return DNS_PARSE_IGNORED;
    if (flags & 0x0200)
        return DNS_ERR_TRUNCATED; /* Retry a truncated UDP answer via TCP. */
    if ((flags & 15) == 3)
        return DNS_ERR_NXDOMAIN; /* NXDOMAIN. */
    if ((flags & 15) != 0)
        return DNS_ERR_UNRESOLVED;
    at += 4;
    size_t answer_start = at;
    char current[DNS_NAME_MAX + 1];
    strcpy(current, question);
    for (unsigned chain = 0; chain <= DNS_CNAME_LIMIT; chain++) {
        at = answer_start;
        char next[DNS_NAME_MAX + 1] = {0};
        for (size_t i = 0; i < answers; i++) {
            if (read_name(packet, size, &at, name) || at + 10 > size)
                return DNS_ERR_BAD_RESPONSE;
            uint16_t type = get16(packet + at);
            uint16_t klass = get16(packet + at + 2);
            size_t length = get16(packet + at + 8);
            at += 10;
            if (length > size - at)
                return DNS_ERR_BAD_RESPONSE;
            if (klass == 1 && !strcmp(name, current)) {
                if (type == 1 && length == 4) {
                    *address = get32(packet + at);
                    return 0;
                }
                if (type == 5) {
                    size_t end = at + length, cursor = at;
                    if (read_name(packet, size, &cursor, next) || cursor != end)
                        return DNS_ERR_BAD_RESPONSE;
                }
            }
            at += length;
        }
        if (!next[0]) {
            if (strcmp(current, question)) {
                strcpy(alias, current);
                return DNS_PARSE_ALIAS;
            }
            return DNS_ERR_UNRESOLVED;
        }
        strcpy(current, next);
    }
    strcpy(alias, current);
    return DNS_PARSE_ALIAS;
}

static int tcp_read_exact(int fd, uint8_t *data, size_t length, uint64_t started)
{
    size_t used = 0;
    while (used < length) {
        utimespec_t clock;
        int clock_error = clock_getmonotonic(&clock);
        if (clock_error < 0)
            return clock_error;
        uint64_t now = clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
        if (now < started || now - started >= DNS_TCP_TIMEOUT_MS)
            return OS_ERR_TIMEOUT;
        size_t piece = length - used;
        if (piece > TCP_RECV_MAX)
            piece = TCP_RECV_MAX;
        int got = tcp_recv(fd, data + used, piece, DNS_TCP_TIMEOUT_MS - (now - started));
        if (got <= 0)
            return got < 0 ? got : OS_ERR_IO;
        used += got;
    }
    return 0;
}

static int query_tcp(const uint8_t *query, size_t query_bytes, const char *name, uint32_t server,
                     uint16_t id, uint32_t *address, char alias[DNS_NAME_MAX + 1])
{
    udp_peer_t destination = {.ip = server, .port = DNS_PORT};
    int fd = tcp_connect(&destination, DNS_TCP_TIMEOUT_MS);
    if (fd < 0)
        return fd;
    uint8_t framed[DNS_PACKET_MAX + 2];
    put16(framed, (uint16_t)query_bytes);
    memcpy(framed + 2, query, query_bytes);
    int result = OS_ERR_IO;
    int sent = tcp_send(fd, framed, query_bytes + 2, DNS_TCP_TIMEOUT_MS);
    if (sent != (int)query_bytes + 2) {
        if (sent < 0)
            result = sent;
        goto out;
    }
    utimespec_t clock;
    result = clock_getmonotonic(&clock);
    if (result < 0)
        goto out;
    uint64_t started = clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
    uint8_t prefix[2];
    result = tcp_read_exact(fd, prefix, sizeof(prefix), started);
    if (result < 0)
        goto out;
    size_t response_bytes = get16(prefix);
    if (response_bytes < 12) {
        result = DNS_ERR_BAD_RESPONSE;
        goto out;
    }
    uint8_t *response = malloc(response_bytes);
    if (!response) {
        result = OS_ERR_NO_MEMORY;
        goto out;
    }
    result = tcp_read_exact(fd, response, response_bytes, started);
    if (result == 0) {
        result = parse_answer(response, response_bytes, id, name, address, alias);
        if (result == DNS_PARSE_IGNORED)
            result = DNS_ERR_BAD_RESPONSE;
    }
    free(response);
out:
    if (result == 0 || result == DNS_PARSE_ALIAS || result == DNS_ERR_NXDOMAIN)
        (void)tcp_close(fd, 3000);
    else
        close(fd);
    return result;
}

static int query_one(int socket_fd, const char *name, uint32_t server, uint16_t id,
                     uint32_t *address, char alias[DNS_NAME_MAX + 1])
{
    uint8_t query[DNS_PACKET_MAX], response[DNS_PACKET_MAX];
    int bytes = make_query(name, id, query);
    if (bytes < 0)
        return DNS_ERR_INVALID_INPUT;
    udp_peer_t destination = {.ip = server, .port = DNS_PORT};
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        int sent = udp_sendto(socket_fd, &destination, query, bytes);
        if (sent != bytes)
            return sent < 0 ? sent : OS_ERR_IO;
        utimespec_t clock;
        int clock_error = clock_getmonotonic(&clock);
        if (clock_error < 0)
            return clock_error;
        uint64_t started = clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
        uint32_t timeout = 1000U << attempt;
        for (;;) {
            clock_error = clock_getmonotonic(&clock);
            if (clock_error < 0)
                return clock_error;
            uint64_t now = clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
            if (now - started >= timeout)
                break;
            udp_peer_t source;
            int size = udp_recvfrom(socket_fd, &source, response, sizeof(response),
                                    timeout - (now - started));
            if (size == NET_ERR_TIMEOUT)
                break;
            if (size == NET_UDP_ERR_TRUNCATED) {
                if (source.ip != server || source.port != DNS_PORT)
                    continue;
                return query_tcp(query, bytes, name, server, id, address, alias);
            }
            if (size < 0)
                return size;
            if (source.ip != server || source.port != DNS_PORT)
                continue;
            int result = parse_answer(response, size, id, name, address, alias);
            if (result == DNS_ERR_TRUNCATED)
                return query_tcp(query, bytes, name, server, id, address, alias);
            if (result != DNS_PARSE_IGNORED)
                return result;
        }
    }
    return OS_ERR_TIMEOUT;
}

int dns_resolve_ipv4_at(const char *name, uint32_t server, uint32_t *address)
{
    if (!address)
        return DNS_ERR_INVALID_INPUT;
    if (!server)
        return DNS_ERR_NO_SERVER;
    char current[DNS_NAME_MAX + 1];
    if (canonical_name(name, current))
        return DNS_ERR_INVALID_INPUT;
    int socket_fd = udp_open(0);
    if (socket_fd < 0)
        return socket_fd;
    utimespec_t clock;
    int clock_error = clock_getmonotonic(&clock);
    if (clock_error < 0) {
        close(socket_fd);
        return clock_error;
    }
    uint16_t id = (uint16_t)(clock.tv_nsec ^ clock.tv_sec ^ server);
    int result = DNS_ERR_UNRESOLVED;
    for (unsigned chain = 0; chain <= DNS_CNAME_LIMIT; chain++) {
        char alias[DNS_NAME_MAX + 1] = {0};
        result = query_one(socket_fd, current, server, ++id, address, alias);
        if (result != DNS_PARSE_ALIAS)
            break;
        strcpy(current, alias);
    }
    close(socket_fd);
    return result == DNS_PARSE_ALIAS ? DNS_ERR_UNRESOLVED : result;
}

int dns_resolve_ipv4(const char *name, uint32_t *address)
{
    /* netmanager publishes the resolver chosen by the active default route. */
    int fd = open("/run/network/resolver", O_RDONLY, 0);
    if (fd >= 0) {
        char text[32];
        ssize_t n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n > 1 && n < (ssize_t)sizeof(text) && text[n - 1] == '\n') {
            uint32_t server;
            text[n - 1] = 0;
            if (!dns_parse_ipv4(text, &server))
                return dns_resolve_ipv4_at(name, server, address);
        }
    }
    net_interface_info_t info;
    int info_error = net_get_info(&info);
    if (info_error < 0)
        return info_error;
    return dns_resolve_ipv4_at(name, info.ipv4.dns, address);
}
