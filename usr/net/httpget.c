#include "sysapi.h"
#include "udns.h"
#include "uprintf.h"
#include "ustring.h"
#include "http_response.h"

static int decimal_port(const char *text, uint16_t *port)
{
    unsigned value = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 6553)
            return -1;
        value = value * 10 + *text - '0';
        if (value > 65535)
            return -1;
    }
    if (!value)
        return -1;
    *port = value;
    return 0;
}

int main(char *argv[])
{
    int argc = 0;
    if (argv)
        while (argc < 7 && argv[argc])
            argc++;
    const char *output = NULL;
    if (argc >= 3 && !strcmp(argv[argc - 2], "-o")) {
        output = argv[argc - 1];
        argc -= 2;
    }
    if (argc < 1 || argc > 5) {
        dprintf(
            2,
            "usage: httpget hostname|IPv4 [path] [port] [connect-IPv4] [source-IPv4] [-o file]\n");
        exit(2);
    }
    const char *host = argv[0];
    const char *path = argc >= 2 ? argv[1] : "/";
    uint16_t port = 80;
    if (argc >= 3 && decimal_port(argv[2], &port)) {
        dprintf(2, "httpget: invalid port\n");
        exit(2);
    }
    if (path[0] != '/' || strchr(host, '\r') || strchr(host, '\n') || strchr(path, '\r') ||
        strchr(path, '\n')) {
        dprintf(2, "httpget: invalid host or path\n");
        exit(2);
    }
    udp_peer_t peer = {.port = port};
    /* The optional address changes only the TCP destination. Keep the Host
     * header intact for a local relay or a specific virtual host. */
    if (argc >= 4 && dns_parse_ipv4(argv[3], &peer.ip)) {
        dprintf(2, "httpget: invalid connect address\n");
        exit(2);
    }
    if (argc < 4 && dns_parse_ipv4(host, &peer.ip) && dns_resolve_ipv4(host, &peer.ip)) {
        dprintf(2, "httpget: cannot resolve %s\n", host);
        exit(1);
    }
    char request[TCP_SEND_MAX];
    int request_bytes = u_format(
        request, sizeof(request),
        "GET %s HTTP/1.1\r\nHost: %s\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
        path, host);
    if (request_bytes <= 0 || request_bytes >= (int)sizeof(request) - 1) {
        printf("httpget: request too long\n");
        exit(1);
    }
    uint32_t source = 0;
    if (argc == 5 && dns_parse_ipv4(argv[4], &source)) {
        dprintf(2, "httpget: invalid source address\n");
        exit(2);
    }
    int fd = source ? tcp_connect_bound(&peer, source, 8000) : tcp_connect(&peer, 8000);
    if (fd < 0) {
        dprintf(2, "httpget: connect failed (%d)\n", fd);
        if (fd == NET_ERR_ICMP) {
            net_icmp_error_t error;
            if (net_get_error(-1, &error) == 1)
                dprintf(2, "httpget: ICMP error type %u code %u\n", error.type, error.code);
        }
        exit(1);
    }
    int result = tcp_send(fd, request, request_bytes, 8000);
    if (result != request_bytes) {
        dprintf(2, "httpget: send failed (%d)\n", result);
        close(fd);
        exit(1);
    }
    if (output)
        exit(http_save_response(fd, output) ? 1 : 0);
    char buffer[1024];
    int failed = 0;
    for (;;) {
        result = tcp_recv(fd, buffer, sizeof(buffer), 8000);
        if (result == 0)
            break;
        if (result < 0) {
            dprintf(2, "httpget: receive failed (%d)\n", result);
            failed = 1;
            break;
        }
        int written = 0;
        while (written < result) {
            ssize_t n = write(1, buffer + written, result - written);
            if (n <= 0) {
                failed = 1;
                break;
            }
            written += n;
        }
        if (failed)
            break;
    }
    if (tcp_close(fd, 3000))
        failed = 1;
    exit(failed ? 1 : 0);
}
