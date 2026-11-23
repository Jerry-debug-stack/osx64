#include "sysapi.h"
#include "udns.h"
#include "uconst.h"
#include "uio.h"
#include "uprintf.h"
#include "ustring.h"

#define TFTP_BLOCK 512
#define TFTP_RETRY_MS 1000
#define TFTP_RETRIES 5
#define TFTP_RRQ 1
#define TFTP_WRQ 2
#define TFTP_DATA 3
#define TFTP_ACK 4
#define TFTP_ERROR 5

/* A server ERROR is printed at receipt and is distinct from a timeout.
 * The timeout value matches the UDP syscall result passed through here. */
enum tftp_receive_result {
    TFTP_RECEIVE_TIMEOUT = NET_ERR_TIMEOUT,
    TFTP_RECEIVE_SERVER_ERROR = OS_ERR_REMOTE_REJECTED,
};

static uint16_t number(const unsigned char *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static void set_number(unsigned char *p, uint16_t n)
{
    p[0] = n >> 8;
    p[1] = n;
}

static int decimal(const char *text, unsigned max, unsigned *result)
{
    unsigned value = 0;
    if (!text || !*text) return -1;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9' || value > (max - (*p - '0')) / 10)
            return -1;
        value = value * 10 + *p - '0';
    }
    *result = value;
    return 0;
}

static int request(unsigned char *out, int opcode, const char *name)
{
    size_t length = strlen(name);
    if (!length) return OS_ERR_INVALID;
    if (length > 500) return OS_ERR_TOO_LARGE;
    set_number(out, opcode);
    memcpy(out + 2, name, length + 1);
    memcpy(out + 3 + length, "octet", 6);
    return length + 9;
}

static int send_packet(int fd, const udp_peer_t *peer,
                       const unsigned char *packet, size_t size)
{
    int sent = udp_sendto(fd, peer, packet, size);
    if (sent < 0)
        return sent;
    return sent == (int)size ? 0 : OS_ERR_IO;
}

static void unknown_tid(int fd, const udp_peer_t *peer)
{
    static const unsigned char error[] = {0, TFTP_ERROR, 0, 5,
                                           'U','n','k','n','o','w','n',' ','T','I','D',0};
    send_packet(fd, peer, error, sizeof(error));
}

static int uptime_ms(uint64_t *value)
{
    utimespec_t now;
    int result = clock_getmonotonic(&now);
    if (result < 0) return result;
    *value = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return 0;
}

/* A response from the server's first transfer port fixes the peer TID. */
static int receive_packet(int fd, udp_peer_t *server, int *tid_known,
                          unsigned char *packet, size_t capacity,
                          uint16_t initial_opcode, uint16_t initial_block)
{
    uint64_t started, now;
    int result = uptime_ms(&started);
    if (result < 0) return result;
    for (;;) {
        result = uptime_ms(&now);
        if (result < 0) return result;
        if (now - started >= TFTP_RETRY_MS) return TFTP_RECEIVE_TIMEOUT;
        udp_peer_t source;
        int size = udp_recvfrom(fd, &source, packet, capacity,
                                TFTP_RETRY_MS - (uint32_t)(now - started));
        if (size < 0) return size;
        if (source.ip != server->ip) continue;
        if (*tid_known && source.port != server->port) {
            unknown_tid(fd, &source);
            continue;
        }
        if (size < 4) continue;
        /* A rejected RRQ/WRQ may receive ERROR instead of the first DATA or
         * ACK. Accept that first response so the server's reason is shown. */
        if (!*tid_known && number(packet) != TFTP_ERROR &&
            (number(packet) != initial_opcode ||
             number(packet + 2) != initial_block))
            continue;
        if (!*tid_known) {
            if (!source.port) continue;
            server->port = source.port;
            *tid_known = 1;
        }
        if (number(packet) == TFTP_ERROR) {
            packet[size < (int)capacity ? size : (int)capacity - 1] = 0;
            dprintf(2, "tftp: server error %u: %s\n", number(packet + 2),
                   (char *)(packet + 4));
            return TFTP_RECEIVE_SERVER_ERROR;
        }
        return size;
    }
}

static int receive_with_retries(int fd, udp_peer_t *server, int *tid_known,
                                unsigned char *incoming, size_t capacity,
                                const unsigned char *last, size_t last_size,
                                const udp_peer_t *last_peer,
                                uint16_t initial_opcode, uint16_t initial_block)
{
    for (int retry = 0; retry < TFTP_RETRIES; retry++) {
        int size = receive_packet(fd, server, tid_known, incoming, capacity,
                                  initial_opcode, initial_block);
        if (size != TFTP_RECEIVE_TIMEOUT) return size;
        int result = send_packet(fd, last_peer, last, last_size);
        if (result < 0)
            return result;
    }
    return TFTP_RECEIVE_TIMEOUT;
}

static int get_file(int sock, udp_peer_t server, const char *remote,
                    const char *local)
{
    unsigned char outgoing[516], incoming[516];
    int request_size = request(outgoing, TFTP_RRQ, remote);
    if (request_size < 0) return request_size;

    /* VFS rename refuses replacement. Leave an existing destination alone. */
    int existing = open(local, O_RDONLY, 0);
    if (existing >= 0) {
        close(existing);
        dprintf(2, "tftp: destination already exists\n");
        return OS_ERR_EXISTS;
    }
    if (existing != OS_ERR_NOT_FOUND)
        return existing;
    size_t path_len = strlen(local);
    if (path_len + 24 >= USER_PATH_MAX_BYTES) return OS_ERR_TOO_LARGE;
    char temporary[USER_PATH_MAX_BYTES];
    memcpy(temporary, local, path_len);
    u_format(temporary + path_len, sizeof(temporary) - path_len,
             ".tftp.%u", (uint32_t)time());
    int file = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (file < 0) {
        dprintf(2, "tftp: cannot create temporary file\n");
        return file;
    }
    int sent = send_packet(sock, &server, outgoing, request_size);
    if (sent < 0) {
        close(file);
        unlink(temporary);
        return sent;
    }
    int status = OS_ERR_UNCLASSIFIED;
    int tid_known = 0;
    uint16_t expected = 1;
    size_t last_size = request_size;
    udp_peer_t last_peer = server;
    uint64_t total = 0;
    for (;;) {
        int size = receive_with_retries(sock, &server, &tid_known, incoming,
                                        sizeof(incoming), outgoing, last_size,
                                        &last_peer, TFTP_DATA, 1);
        if (size < 0) {
            status = size;
            break;
        }
        if (number(incoming) != TFTP_DATA) continue;
        uint16_t block = number(incoming + 2);
        if (block == (uint16_t)(expected - 1) && tid_known) {
            if (last_peer.port == server.port)
                send_packet(sock, &server, outgoing, last_size);
            continue;
        }
        if (block != expected || size > 516) continue;
        int bytes = size - 4;
        ssize_t written = u_write_all(file, incoming + 4, bytes);
        if (written != bytes) {
            status = written < 0 ? written : OS_ERR_IO;
            break;
        }
        total += bytes;
        set_number(outgoing, TFTP_ACK);
        set_number(outgoing + 2, block);
        last_size = 4;
        last_peer = server;
        sent = send_packet(sock, &server, outgoing, last_size);
        if (sent < 0) {
            status = sent;
            break;
        }
        expected++;
        if (bytes < TFTP_BLOCK) {
            /* Answer one retransmitted final DATA after a lost ACK. */
            int repeat = udp_recvfrom(sock, &last_peer, incoming,
                                      sizeof(incoming), TFTP_RETRY_MS);
            if (repeat >= 4 && last_peer.ip == server.ip &&
                last_peer.port == server.port &&
                number(incoming) == TFTP_DATA &&
                number(incoming + 2) == block)
                send_packet(sock, &server, outgoing, last_size);
            status = 0;
            break;
        }
    }
    int result = close(file);
    if (result < 0 && status == 0) status = result;
    if (!status) status = sync();
    if (!status) status = rename(temporary, local);
    if (!status) {
        status = sync();
        if (status < 0)
            dprintf(2, "tftp: destination renamed, but final sync failed\n");
    }
    if (status) unlink(temporary);
    else printf("tftp: received %lu bytes into %s\n", total, local);
    return status;
}

static int put_file(int sock, udp_peer_t server, const char *remote,
                    const char *local)
{
    int file = open(local, O_RDONLY, 0);
    if (file < 0) {
        dprintf(2, "tftp: cannot open source\n");
        return file;
    }
    stat_t source_stat;
    int result = fstat(file, &source_stat);
    if (result < 0) {
        dprintf(2, "tftp: cannot stat source\n");
        close(file);
        return result;
    }
    if (!S_ISREG(source_stat.mode)) {
        dprintf(2, "tftp: source must be a regular file\n");
        close(file);
        return OS_ERR_INVALID;
    }
    unsigned char outgoing[516], incoming[516];
    int request_size = request(outgoing, TFTP_WRQ, remote);
    if (request_size < 0) {
        close(file);
        return request_size;
    }
    int sent = send_packet(sock, &server, outgoing, request_size);
    if (sent < 0) {
        close(file);
        return sent;
    }
    size_t last_size = request_size;
    udp_peer_t last_peer = server;
    uint16_t awaited = 0;
    uint64_t total = 0;
    int tid_known = 0, status = OS_ERR_UNCLASSIFIED;
    int final = 0;
    for (;;) {
        int size = receive_with_retries(sock, &server, &tid_known, incoming,
                                        sizeof(incoming), outgoing, last_size,
                                        &last_peer, TFTP_ACK, 0);
        if (size < 0) {
            status = size;
            break;
        }
        if (size != 4 || number(incoming) != TFTP_ACK) continue;
        uint16_t block = number(incoming + 2);
        if (block != awaited) {
            if (block == (uint16_t)(awaited - 1) && last_peer.port == server.port)
                send_packet(sock, &server, outgoing, last_size);
            continue;
        }
        if (final) { status = 0; break; }
        int bytes = read(file, (char *)outgoing + 4, TFTP_BLOCK);
        if (bytes < 0) {
            status = bytes;
            break;
        }
        total += bytes;
        final = bytes < TFTP_BLOCK;
        awaited++;
        set_number(outgoing, TFTP_DATA);
        set_number(outgoing + 2, awaited);
        last_size = 4 + bytes;
        last_peer = server;
        sent = send_packet(sock, &server, outgoing, last_size);
        if (sent < 0) {
            status = sent;
            break;
        }
    }
    result = close(file);
    if (result < 0 && status == 0) status = result;
    if (!status) printf("tftp: sent %lu bytes from %s\n", total, local);
    return status;
}

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || !argv[2] || !argv[3] ||
        (argv[4] && argv[5] && argv[6]) ||
        (strcmp(argv[0], "get") && strcmp(argv[0], "put"))) {
        dprintf(2, "usage: tftp get|put IPv4|hostname remote-path local-path [port] [source-IPv4]\n");
        exit(2);
    }
    udp_peer_t server = {.port = 69};
    unsigned port;
    if ((dns_parse_ipv4(argv[1], &server.ip) &&
         dns_resolve_ipv4(argv[1], &server.ip)) ||
        (argv[4] && (decimal(argv[4], 65535, &port) || !port))) {
        dprintf(2, "tftp: invalid address or port\n");
        exit(2);
    }
    if (argv[4]) server.port = port;
    uint32_t source = 0, ifindex = 0;
    if (argv[4] && argv[5]) {
        if (dns_parse_ipv4(argv[5], &source)) {
            dprintf(2, "tftp: invalid source address\n");
            exit(2);
        }
        for (uint32_t index = 1; index <= NET_IF_COUNT_CAP; index++) {
            net_if_info_t info;
            if (net_if_get(index, &info)) break;
            for (unsigned i = 0; i < info.config.address_count; i++)
                if (info.config.addresses[i].address == source)
                    ifindex = index;
        }
        if (!ifindex) {
            dprintf(2, "tftp: source address is not configured\n");
            exit(2);
        }
    }
    int sock = source ? udp_open_bound(0, 0, ifindex, source) : udp_open(0);
    if (sock < 0) {
        dprintf(2, "tftp: cannot open UDP port\n");
        exit(1);
    }
    int result = !strcmp(argv[0], "get") ?
        get_file(sock, server, argv[2], argv[3]) :
        put_file(sock, server, argv[2], argv[3]);
    if (result) {
        net_icmp_error_t error;
        if (net_get_error(sock, &error) == 1) {
            dprintf(2, "tftp: ICMP error type %u code %u for %u.%u.%u.%u:%u",
                   error.type, error.code, error.peer.ip >> 24,
                   (error.peer.ip >> 16) & 255,
                   (error.peer.ip >> 8) & 255, error.peer.ip & 255,
                   error.peer.port);
            if (error.next_hop_mtu)
                dprintf(2, " (next-hop MTU %u)", error.next_hop_mtu);
            dprintf(2, "\n");
        }
    }
    close(sock);
    if (result) dprintf(2, "tftp: transfer failed (%d)\n", result);
    exit(result ? 1 : 0);
}
