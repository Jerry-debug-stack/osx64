#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/net_sockets.h"
#include "psa/crypto.h"
#define time os_sysapi_time_declaration
#define clock_gettime os_sysapi_clock_gettime_declaration
#define clock_settime os_sysapi_clock_settime_declaration
#include "sysapi.h"
#undef time
#undef clock_gettime
#undef clock_settime
#include "uconst.h"
#include "uenv.h"
#include "uerror.h"
#include "udns.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"
#include "http_response.h"

#define CA_MAX_BYTES (512 * 1024)

extern int tls_random(void *context, unsigned char *output, size_t length);

typedef struct tls_stream {
    int fd;
    mbedtls_ssl_context ssl;
} tls_stream_t;

static int bio_send(void *context, const unsigned char *data, size_t size)
{
    tls_stream_t *stream = context;
    if (size > TCP_SEND_MAX)
        size = TCP_SEND_MAX;
    int result = tcp_send(stream->fd, data, size, 8000);
    return result < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : result;
}

static int bio_recv(void *context, unsigned char *data, size_t size)
{
    tls_stream_t *stream = context;
    if (size > TCP_RECV_MAX)
        size = TCP_RECV_MAX;
    int result = tcp_recv(stream->fd, data, size, 8000);
    if (result == NET_ERR_TIMEOUT)
        return MBEDTLS_ERR_SSL_TIMEOUT;
    return result < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : result;
}

static int tls_receive(void *context, void *data, size_t size)
{
    tls_stream_t *stream = context;
    int result = mbedtls_ssl_read(&stream->ssl, data, size);
    if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        return 0;
    return result < 0 ? OS_ERR_IO : result;
}

static int tls_finish(void *context)
{
    tls_stream_t *stream = context;
    int result = mbedtls_ssl_close_notify(&stream->ssl);
    if (result < 0)
        return OS_ERR_IO;
    result = tcp_close(stream->fd, 3000);
    if (result < 0)
        return result;
    stream->fd = -1;
    return 0;
}

static int load_ca(mbedtls_x509_crt *ca)
{
    /* The active user release is always available under /run/os. */
    const char *root = getenv("OS_ROOT");
    if (!root || !*root)
        root = "/run/os";
    char path[256];
    int length = u_format(path, sizeof(path), "%s/etc/ssl/certs/ca.pem", root);
    if (length <= 0 || length >= (int)sizeof(path))
        return OS_ERR_TOO_LARGE;
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    unsigned char *buffer = malloc(CA_MAX_BYTES + 1);
    if (!buffer) {
        close(fd);
        return OS_ERR_NO_MEMORY;
    }
    size_t used = 0;
    int result = 0;
    for (;;) {
        if (used == CA_MAX_BYTES) {
            result = OS_ERR_TOO_LARGE;
            break;
        }
        int got = read(fd, (char *)buffer + used, CA_MAX_BYTES - used);
        if (got < 0) {
            result = got;
            break;
        }
        if (!got)
            break;
        used += got;
    }
    close(fd);
    if (!result && !used)
        result = OS_ERR_BAD_FORMAT;
    if (!result) {
        buffer[used] = 0;
        result = mbedtls_x509_crt_parse(ca, buffer, used + 1);
        if (result > 0 && ca->raw.p) {
            dprintf(2, "httpsget: skipped %d invalid CA certificates\n", result);
            result = 0;
        }
    }
    free(buffer);
    return result;
}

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
    if (argc < 1 || argc > 4) {
        dprintf(2, "usage: httpsget hostname [path] [port] [connect-IPv4] [-o file]\n");
        return 2;
    }
    const char *host = argv[0];
    const char *path = argc >= 2 ? argv[1] : "/";
    uint16_t port = 443;
    if (argc >= 3 && decimal_port(argv[2], &port)) {
        dprintf(2, "httpsget: invalid port\n");
        return 2;
    }
    if (path[0] != '/' || strchr(host, '\r') || strchr(host, '\n') || strchr(path, '\r') ||
        strchr(path, '\n')) {
        dprintf(2, "httpsget: invalid host or path\n");
        return 2;
    }
    udp_peer_t peer = {.port = port};
    if (argc == 4 && dns_parse_ipv4(argv[3], &peer.ip)) {
        dprintf(2, "httpsget: invalid connect address\n");
        return 2;
    }
    if (argc != 4 && dns_parse_ipv4(host, &peer.ip) && dns_resolve_ipv4(host, &peer.ip)) {
        dprintf(2, "httpsget: cannot resolve %s\n", host);
        return 1;
    }
    char request[TCP_SEND_MAX];
    int request_bytes = u_format(
        request, sizeof(request),
        "GET %s HTTP/1.1\r\nHost: %s\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
        path, host);
    if (request_bytes <= 0 || request_bytes >= (int)sizeof(request) - 1) {
        dprintf(2, "httpsget: request too long\n");
        return 2;
    }

    int result = 1;
    int rc;
    mbedtls_ssl_config config;
    mbedtls_x509_crt ca;
    tls_stream_t stream = {.fd = -1};
    mbedtls_ssl_config_init(&config);
    mbedtls_x509_crt_init(&ca);
    mbedtls_ssl_init(&stream.ssl);
    if (psa_crypto_init() != PSA_SUCCESS) {
        dprintf(2, "httpsget: crypto initialization failed\n");
        goto out;
    }
    rc = load_ca(&ca);
    if (rc) {
        dprintf(2, "httpsget: CA bundle unavailable or invalid (%d)\n", rc);
        goto out;
    }
    rc = mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc)
        goto tls_error;
    mbedtls_ssl_conf_authmode(&config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&config, &ca, NULL);
    mbedtls_ssl_conf_rng(&config, tls_random, NULL);
    rc = mbedtls_ssl_setup(&stream.ssl, &config);
    if (rc)
        goto tls_error;
    rc = mbedtls_ssl_set_hostname(&stream.ssl, host);
    if (rc)
        goto tls_error;
    stream.fd = tcp_connect(&peer, 8000);
    if (stream.fd < 0) {
        dprintf(2, "httpsget: connect failed (%d)\n", stream.fd);
        goto out;
    }
    mbedtls_ssl_set_bio(&stream.ssl, &stream, bio_send, bio_recv, NULL);
    rc = mbedtls_ssl_handshake(&stream.ssl);
    if (rc)
        goto tls_error;
    if (mbedtls_ssl_get_verify_result(&stream.ssl)) {
        dprintf(2, "httpsget: certificate verification failed (%u)\n",
                mbedtls_ssl_get_verify_result(&stream.ssl));
        goto out;
    }
    size_t sent = 0;
    while (sent < (size_t)request_bytes) {
        rc = mbedtls_ssl_write(&stream.ssl, (const unsigned char *)request + sent,
                               request_bytes - sent);
        if (rc <= 0)
            goto tls_error;
        sent += rc;
    }
    if (output) {
        result =
            http_save_response_stream(&stream, tls_receive, tls_finish, "httpsget", output) ? 1 : 0;
    } else {
        result = 0;
        char buffer[1024];
        for (;;) {
            rc = mbedtls_ssl_read(&stream.ssl, (unsigned char *)buffer, sizeof(buffer));
            if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
                break;
            if (rc < 0) {
                result = 1;
                goto tls_error;
            }
            int offset = 0;
            while (offset < rc) {
                ssize_t n = write(1, buffer + offset, rc - offset);
                if (n <= 0) {
                    result = 1;
                    goto out;
                }
                offset += n;
            }
        }
        if (tls_finish(&stream))
            result = 1;
    }
    goto out;
tls_error:
    if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        uint32_t flags = mbedtls_ssl_get_verify_result(&stream.ssl);
        if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH)
            dprintf(2, "httpsget: certificate hostname mismatch\n");
        else if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
            dprintf(2, "httpsget: certificate issuer is not trusted\n");
        else if (flags & MBEDTLS_X509_BADCERT_EXPIRED)
            dprintf(2, "httpsget: certificate expired\n");
        else if (flags & MBEDTLS_X509_BADCERT_FUTURE)
            dprintf(2, "httpsget: certificate is not yet valid\n");
        else
            dprintf(2, "httpsget: certificate validation failed (%u)\n", flags);
    } else {
        dprintf(2, "httpsget: TLS error (%d)\n", rc);
    }
out:
    if (stream.fd >= 0)
        close(stream.fd);
    mbedtls_ssl_free(&stream.ssl);
    mbedtls_ssl_config_free(&config);
    mbedtls_x509_crt_free(&ca);
    mbedtls_psa_crypto_free();
    return result;
}
