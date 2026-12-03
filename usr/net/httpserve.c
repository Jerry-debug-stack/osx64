#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "uerror.h"

#define REQUEST_MAX 2048
#define SERVE_MAX_BYTES (16U * 1024U * 1024U)

static int port_number(const char *text, uint16_t *port)
{
    unsigned value = 0;
    if (!text || !*text)
        return -1;
    while (*text) {
        if (*text < '0' || *text > '9' || value > 6553)
            return -1;
        value = value * 10 + *text++ - '0';
        if (value > 65535)
            return -1;
    }
    if (!value)
        return -1;
    *port = value;
    return 0;
}

static int direct_peer(const udp_peer_t *peer)
{
    for (uint32_t index = 1; index <= NET_IF_COUNT_CAP; index++) {
        net_if_info_t info;
        if (net_if_get(index, &info))
            break;
        if (!info.link_up)
            continue;
        for (unsigned i = 0; i < info.config.address_count; i++) {
            net_if_address_t *addr = &info.config.addresses[i];
            if (addr->netmask && (peer->ip & addr->netmask) == (addr->address & addr->netmask))
                return 1;
        }
    }
    return 0;
}

static int send_all(int fd, const char *data, size_t length)
{
    while (length) {
        size_t piece = length < TCP_SEND_MAX ? length : TCP_SEND_MAX;
        int sent = tcp_send(fd, data, piece, 8000);
        if (sent < 0)
            return sent;
        if (!sent || sent > (int)piece)
            return OS_ERR_IO;
        data += sent;
        length -= sent;
    }
    return 0;
}

static int send_status(int fd, unsigned status, const char *reason, const char *body)
{
    char header[256];
    size_t length = strlen(body);
    int used = u_format(header, sizeof(header),
                        "HTTP/1.0 %u %s\r\nContent-Length: %lu\r\n"
                        "Content-Type: text/plain\r\nConnection: close\r\n\r\n",
                        status, reason, (uint64_t)length);
    if (used <= 0 || used >= (int)sizeof(header))
        return OS_ERR_TOO_LARGE;
    int result = send_all(fd, header, used);
    return result < 0 ? result : send_all(fd, body, length);
}

static int request_status(int fd)
{
    char request[REQUEST_MAX];
    size_t used = 0;
    while (used < sizeof(request)) {
        size_t capacity = sizeof(request) - used;
        if (capacity > TCP_RECV_MAX)
            capacity = TCP_RECV_MAX;
        int got = tcp_recv(fd, request + used, capacity, 5000);
        if (got < 0)
            return got;
        if (!got)
            return 400;
        used += got;
        for (size_t i = 3; i < used; i++)
            if (request[i - 3] == '\r' && request[i - 2] == '\n' && request[i - 1] == '\r' &&
                request[i] == '\n') {
                size_t line = 0;
                while (line + 1 < i && !(request[line] == '\r' && request[line + 1] == '\n'))
                    line++;
                if (line + 1 >= i || line >= 64)
                    return 400;
                request[line] = 0;
                if (strncmp(request, "GET ", 4) != 0)
                    return 405;
                if (strcmp(request, "GET / HTTP/1.0") != 0 &&
                    strcmp(request, "GET / HTTP/1.1") != 0)
                    return 404;
                return 200;
            }
    }
    return 431;
}

static int serve_file(int fd, const char *path)
{
    int file = open(path, O_RDONLY | O_NOFOLLOW, 0);
    if (file == OS_ERR_NOT_FOUND)
        return send_status(fd, 404, "Not Found", "not found\n");
    if (file < 0) {
        dprintf(2, "httpserve: open %s failed (%d)\n", path, file);
        return send_status(fd, 500, "Internal Server Error", "file unavailable\n");
    }
    stat_t stat;
    int result = fstat(file, &stat);
    if (result < 0) {
        close(file);
        dprintf(2, "httpserve: fstat %s failed (%d)\n", path, result);
        return send_status(fd, 500, "Internal Server Error", "file unavailable\n");
    }
    if (!S_ISREG(stat.mode)) {
        close(file);
        return send_status(fd, 403, "Forbidden", "not a regular file\n");
    }
    if (stat.file_size > SERVE_MAX_BYTES) {
        close(file);
        dprintf(2, "httpserve: file %s exceeds limit (%d)\n", path, OS_ERR_TOO_LARGE);
        return send_status(fd, 500, "Internal Server Error", "file too large\n");
    }
    char header[256];
    int used = u_format(header, sizeof(header),
                        "HTTP/1.0 200 OK\r\nContent-Length: %lu\r\n"
                        "Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                        stat.file_size);
    if (used <= 0 || used >= (int)sizeof(header)) {
        close(file);
        return OS_ERR_TOO_LARGE;
    }
    result = send_all(fd, header, used);
    if (result < 0) {
        close(file);
        return result;
    }
    uint64_t remaining = stat.file_size;
    char bytes[TCP_SEND_MAX];
    while (remaining) {
        size_t want = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
        ssize_t got = read(file, bytes, want);
        if (got <= 0) {
            close(file);
            return got < 0 ? (int)got : OS_ERR_TRUNCATED;
        }
        result = send_all(fd, bytes, got);
        if (result < 0) {
            close(file);
            return result;
        }
        remaining -= got;
    }
    return close(file);
}

int main(char *argv[])
{
    uint16_t port;
    if (!argv || !argv[0] || !argv[1] || argv[2] || port_number(argv[0], &port) ||
        argv[1][0] != '/') {
        dprintf(2, "usage: httpserve port /absolute/file\n");
        return 2;
    }
    int listener = tcp_listen(port);
    if (listener < 0) {
        dprintf(2, "httpserve: cannot listen on port %u (%d)\n", port, listener);
        return 1;
    }
    printf("httpserve: serving %s on port %u (direct subnet only)\n", argv[1], port);
    for (;;) {
        udp_peer_t peer;
        int client = tcp_accept(listener, &peer, 10000);
        if (client == NET_ERR_TIMEOUT || client == NET_TCP_ERR_ACCEPT_RETRY)
            continue;
        if (client < 0) {
            dprintf(2, "httpserve: accept failed (%d)\n", client);
            break;
        }
        if (direct_peer(&peer)) {
            int status = request_status(client);
            if (status < 0) {
                dprintf(2, "httpserve: request failed (%d)\n", status);
                tcp_close(client, 3000);
                continue;
            }
            int result =
                status == 200   ? serve_file(client, argv[1])
                : status == 431 ? send_status(client, 431, "Request Header Fields Too Large",
                                              "request too long\n")
                : status == 405 ? send_status(client, 405, "Method Not Allowed", "GET only\n")
                : status == 404 ? send_status(client, 404, "Not Found", "path not found\n")
                                : send_status(client, 400, "Bad Request", "bad request\n");
            if (result < 0)
                dprintf(2, "httpserve: transfer ended early (%d)\n", result);
        }
        tcp_close(client, 3000);
    }
    close(listener);
    dprintf(2, "httpserve: listener stopped\n");
    return 1;
}
