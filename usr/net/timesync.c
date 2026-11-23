#include "sysapi.h"
#include "uconst.h"
#include "udns.h"
#include "uprintf.h"
#include "ustring.h"

#define NTP_PORT 123
#define NTP_BYTES 48
#define NTP_UNIX_EPOCH 2208988800ULL
#define NTP_TIMEOUT_MS 3000
#define NTP_RETRY_MS 60000
#define NTP_SUCCESS_MS 3600000
#define NTP_MIN_UNIX 946684800ULL  /* 2000-01-01 */
#define NTP_MAX_UNIX 4102444800ULL /* 2100-01-01 */
#define SERVER_FILE "/root/etc/time/server"
#define STATUS_FILE "/run/timesync.status"
#define RTC_SYNC_FILE "/sys/time/rtc_sync"

/* The network clock may be correct even if persisting it to RTC fails. */
enum sync_result { SYNC_NETWORK_FAILED = -1, SYNC_COMPLETE = 0,
                   SYNC_RTC_FAILED = 1 };

static int sync_rtc(void)
{
    int fd = open(RTC_SYNC_FILE, O_WRONLY, 0);
    if (fd < 0) return -1;
    ssize_t written = write(fd, "1\n", 2);
    int closed = close(fd);
    return written == 2 && closed == 0 ? 0 : -1;
}

static void publish_status(const char *state, const char *server,
                           uint64_t epoch)
{
    char line[320];
    unsigned length = u_format(line, sizeof(line), "%s %s epoch=%lu\n",
                               state, server, epoch);
    int fd = open(STATUS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)write(fd, line, length);
        close(fd);
    }
}

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static uint64_t milliseconds(const utimespec_t *time)
{
    return time->tv_sec * 1000 + time->tv_nsec / 1000000;
}

static int ntp_milliseconds(const uint8_t *timestamp, uint64_t *result)
{
    uint64_t seconds = get32(timestamp);
    /* Interpret post-2036 timestamps as era 1. Ancient pre-1970 servers
     * are not useful for setting this OS's clock. */
    if (seconds < NTP_UNIX_EPOCH) seconds += 1ULL << 32;
    seconds -= NTP_UNIX_EPOCH;
    if (seconds < NTP_MIN_UNIX || seconds >= NTP_MAX_UNIX) return -1;
    *result = seconds * 1000 +
              ((uint64_t)get32(timestamp + 4) * 1000 >> 32);
    return 0;
}

static int server_address(const char *name, uint32_t *address,
                          uint16_t *port)
{
    char host[256];
    size_t length = strlen(name);
    if (!length || length >= sizeof(host)) return -1;
    memcpy(host, name, length + 1);
    *port = NTP_PORT;
    char *colon = strchr(host, ':');
    if (colon) {
        *colon++ = 0;
        if (!*colon) return -1;
        unsigned value = 0;
        for (; *colon; colon++) {
            if (*colon < '0' || *colon > '9') return -1;
            unsigned digit = *colon - '0';
            if (value > (65535U - digit) / 10) return -1;
            value = value * 10 + digit;
        }
        if (!value) return -1;
        *port = value;
    }
    if (!dns_parse_ipv4(host, address)) return 0;
    return dns_resolve_ipv4(host, address);
}

static int configured_server(char server[256])
{
    int fd = open(SERVER_FILE, O_RDONLY, 0);
    if (fd < 0) {
        strcpy(server, "pool.ntp.org");
        return 0;
    }
    ssize_t n = read(fd, server, 255);
    char extra;
    int complete = n >= 0 && read(fd, &extra, 1) == 0;
    close(fd);
    if (!complete) return -1;
    server[n] = 0;
    while (n && (server[n - 1] == '\n' || server[n - 1] == '\r' ||
                 server[n - 1] == ' ')) server[--n] = 0;
    return n ? 0 : -1;
}

static int synchronized_once(const char *server, int daemon)
{
    int available = 0;
    for (uint32_t index = 1; index <= NET_IF_COUNT_CAP; index++) {
        net_if_info_t info;
        if (net_if_get(index, &info)) break;
        if (info.link_up && info.config.address_count) available = 1;
    }
    if (!available) return -1;
    uint32_t address;
    uint16_t port;
    if (server_address(server, &address, &port)) return -1;
    int fd = udp_open(0);
    if (fd < 0) return -1;
    uint8_t request[NTP_BYTES] = {0};
    uint8_t reply[512];
    request[0] = (4 << 3) | 3; /* version 4, unicast client mode */
    utimespec_t wall_before, wall_after, mono_before, mono_after;
    if (clock_getmonotonic(&mono_before) || clock_gettime(&wall_before))
        goto fail;
    uint64_t ntp_seconds = wall_before.tv_sec + NTP_UNIX_EPOCH;
    put32(request + 40, (uint32_t)ntp_seconds);
    put32(request + 44,
          (uint32_t)((wall_before.tv_nsec << 32) / 1000000000ULL));
    udp_peer_t peer = {.ip = address, .port = port};
    if (udp_sendto(fd, &peer, request, sizeof(request)) != sizeof(request))
        goto fail;
    udp_peer_t source;
    int received = udp_recvfrom(fd, &source, reply, sizeof(reply),
                                NTP_TIMEOUT_MS);
    if (clock_gettime(&wall_after) || clock_getmonotonic(&mono_after))
        goto fail;
    close(fd);
    if (received < NTP_BYTES || source.ip != address ||
        source.port != port || (reply[0] >> 6) == 3 ||
        (reply[0] & 7) != 4 ||
        ((reply[0] >> 3) & 7) < 3 ||
        ((reply[0] >> 3) & 7) > 4 ||
        reply[1] == 0 || reply[1] >= 16 ||
        memcmp(reply + 24, request + 40, 8)) return -1;
    uint64_t t2, t3;
    if (ntp_milliseconds(reply + 32, &t2) ||
        ntp_milliseconds(reply + 40, &t3) || t3 < t2) return -1;
    uint64_t mono_start = milliseconds(&mono_before);
    uint64_t mono_end = milliseconds(&mono_after);
    if (mono_end < mono_start || mono_end - mono_start > NTP_TIMEOUT_MS + 1000)
        return -1;
    uint64_t t1 = milliseconds(&wall_before);
    uint64_t t4 = milliseconds(&wall_after);
    int64_t offset = ((int64_t)t2 - (int64_t)t1 +
                      (int64_t)t3 - (int64_t)t4) / 2;
    int64_t corrected = (int64_t)t4 + offset;
    if (corrected < (int64_t)(NTP_MIN_UNIX * 1000) ||
        corrected >= (int64_t)(NTP_MAX_UNIX * 1000)) return -1;
    utimespec_t set = {
        .tv_sec = (uint64_t)corrected / 1000,
        .tv_nsec = ((uint64_t)corrected % 1000) * 1000000,
    };
    if (clock_settime(&set)) return -1;
    int rtc_result = sync_rtc();
    if (daemon)
        publish_status(rtc_result ? "rtc-write-failed" : "synchronized",
                       server, set.tv_sec);
    printf("timesync: %u.%u.%u.%u:%u, clock moved %lu ms %s\n",
           address >> 24, (address >> 16) & 255,
           (address >> 8) & 255, address & 255, port,
           (uint64_t)(offset < 0 ? -offset : offset),
           offset < 0 ? "backward" : "forward");
    if (rtc_result) {
        dprintf(2, "timesync: system clock set, RTC writeback failed\n");
        return SYNC_RTC_FAILED;
    }
    return SYNC_COMPLETE;
fail:
    close(fd);
    return -1;
}

int main(char *argv[])
{
    int daemon = argv && argv[0] && !strcmp(argv[0], "--daemon");
    const char *argument = argv && argv[daemon ? 1 : 0]
                         ? argv[daemon ? 1 : 0] : NULL;
    if (argument && argv[daemon ? 2 : 1]) {
        dprintf(2, "usage: timesync [--daemon] [IPv4[:port]|hostname]\n");
        return 2;
    }
    if (!daemon && argv && argv[0] && !argument) return 2;
    if (!daemon && argument && !strcmp(argument, "--daemon")) return 2;
    char configured[256];
    if (!argument && configured_server(configured)) {
        dprintf(2, "timesync: invalid %s\n", SERVER_FILE);
        if (!daemon) return 1;
        configured[0] = 0;
    }
    const char *server = argument ? argument : configured;
    if (!daemon) {
        int result = synchronized_once(server, 0);
        if (result == SYNC_NETWORK_FAILED) {
            printf("timesync: no valid reply from %s\n", server);
            return 1;
        }
        return result == SYNC_COMPLETE ? 0 : 1;
    }
    for (;;) {
        if (!argument && configured_server(configured)) configured[0] = 0;
        int result = *server ? synchronized_once(server, 1) : -1;
        if (result == SYNC_NETWORK_FAILED) {
            publish_status("waiting", server, time());
            printf("timesync: waiting for valid reply from %s\n", server);
        }
        if (sleep_ms(result == SYNC_COMPLETE ? NTP_SUCCESS_MS : NTP_RETRY_MS))
            return 0;
    }
}
