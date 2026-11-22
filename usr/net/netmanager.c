/* One-interface network policy. DHCP owns its lease; this process owns its child. */
#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uprintf.h"
#include "usignal.h"
#include "ustring.h"

#define LOCAL_CONFIG "/root/etc/network/ethernet.conf"
#define STATUS_DIR "/run/network"
#define STATUS_FILE STATUS_DIR "/status"

enum mode { MODE_DHCP, MODE_BOOT, MODE_STATIC };
typedef struct {
    enum mode mode;
    net_ipv4_config_t ipv4;
    unsigned fields;
    char source[128];
} policy_t;

static volatile int stopping;

static void on_term(int signum)
{
    (void)signum;
    stopping = 1;
}

static int parse_ip(const char *text, uint32_t *out)
{
    uint32_t part[4] = {0};
    int field = 0, digits = 0;
    if (!text || !*text) return -1;
    for (; *text; text++) {
        if (*text == '.') {
            if (!digits || field == 3) return -1;
            field++;
            digits = 0;
        } else if (*text >= '0' && *text <= '9') {
            if (++digits > 3) return -1;
            part[field] = part[field] * 10 + *text - '0';
            if (part[field] > 255) return -1;
        } else return -1;
    }
    if (field != 3 || !digits) return -1;
    *out = part[0] << 24 | part[1] << 16 | part[2] << 8 | part[3];
    return 0;
}

static int parse_file(int fd, policy_t *policy)
{
    char data[512];
    ssize_t count = read(fd, data, sizeof(data) - 1);
    char extra;
    int complete = count >= 0 && read(fd, &extra, 1) == 0;
    close(fd);
    if (!complete) return -1;
    data[count] = 0;
    unsigned seen = 0;
    for (char *line = data; *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        else next = line + strlen(line);
        size_t length = strlen(line);
        if (length && line[length - 1] == '\r') line[length - 1] = 0;
        if (*line && *line != '#') {
            char *value = strchr(line, '=');
            if (!value || value == line || !value[1]) return -1;
            *value++ = 0;
            unsigned bit;
            if (!strcmp(line, "Mode")) {
                bit = 1;
                if (!strcmp(value, "dhcp")) policy->mode = MODE_DHCP;
                else if (!strcmp(value, "boot")) policy->mode = MODE_BOOT;
                else if (!strcmp(value, "static")) policy->mode = MODE_STATIC;
                else return -1;
            } else {
                uint32_t *field;
                if (!strcmp(line, "Address")) {
                    bit = 2; field = &policy->ipv4.address;
                } else if (!strcmp(line, "Netmask")) {
                    bit = 4; field = &policy->ipv4.netmask;
                } else if (!strcmp(line, "Gateway")) {
                    bit = 8; field = &policy->ipv4.gateway;
                } else if (!strcmp(line, "DNS")) {
                    bit = 16; field = &policy->ipv4.dns;
                } else return -1;
                if (parse_ip(value, field)) return -1;
            }
            if (seen & bit) return -1;
            seen |= bit;
        }
        line = next;
    }
    if (!(seen & 1) ||
        (policy->mode == MODE_STATIC &&
         ((seen & 6) != 6 || !policy->ipv4.address ||
          !policy->ipv4.netmask)) ||
        (policy->mode != MODE_STATIC && (seen & 14)) ||
        (policy->mode == MODE_DHCP && (seen & 16) && !policy->ipv4.dns))
        return -1;
    policy->fields = seen;
    return 0;
}

static int load_policy(policy_t *policy)
{
    memset(policy, 0, sizeof(*policy));
    policy->mode = MODE_DHCP;
    strcpy(policy->source, "builtin");
    int fd = open(LOCAL_CONFIG, O_RDONLY | O_NOFOLLOW, 0);
    if (fd >= 0) {
        strcpy(policy->source, LOCAL_CONFIG);
        return parse_file(fd, policy);
    }
    const char *root = getenv("OS_ROOT");
    char path[128];
    if (root && u_format(path, sizeof(path), "%s/etc/network/default.conf",
                         root) < sizeof(path)) {
        fd = open(path, O_RDONLY | O_NOFOLLOW, 0);
        if (fd >= 0) {
            strcpy(policy->source, path);
            return parse_file(fd, policy);
        }
    }
    return 0;
}

static const char *mode_name(enum mode mode)
{
    return mode == MODE_DHCP ? "dhcp" : mode == MODE_BOOT ? "boot" : "static";
}

static void ip_text(char *out, size_t size, uint32_t ip)
{
    u_format(out, size, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255,
             (ip >> 8) & 255, ip & 255);
}

static void status(const policy_t *policy, const char *state, int child)
{
    net_interface_info_t info;
    memset(&info, 0, sizeof(info));
    (void)net_get_info(&info);
    char address[20], gateway[20], dns[20], line[360];
    ip_text(address, sizeof(address), info.ipv4.address);
    ip_text(gateway, sizeof(gateway), info.ipv4.gateway);
    ip_text(dns, sizeof(dns), info.ipv4.dns);
    unsigned n = u_format(line, sizeof(line),
        "source=%s mode=%s state=%s link=%s address=%s gateway=%s dns=%s dhcp_pid=%d\n",
        policy->source, mode_name(policy->mode), state,
        info.link_up ? "up" : "down", address, gateway, dns, child);
    (void)mkdir(STATUS_DIR, 0755);
    int fd = open(STATUS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)write(fd, line, n);
        (void)close(fd);
    }
}

static int launch_dhcp(const policy_t *policy)
{
    const char *root = getenv("OS_ROOT");
    char path[128], dns[20];
    if (!root || u_format(path, sizeof(path), "%s/bin/dhcp", root) >= sizeof(path))
        return -1;
    ip_text(dns, sizeof(dns), policy->ipv4.dns);
    int pid = fork();
    if (pid != 0) return pid;
    char *args[] = {path, "--managed", NULL, NULL};
    if (policy->fields & 16) args[2] = dns;
    char *env[] = {NULL};
    execve(path, args, env);
    exit(127);
}

static void stop_child(int child)
{
    if (child <= 0) return;
    (void)kill(child, SIGTERM);
    for (int i = 0; i < 50; i++) {
        int status;
        if (waitpid_nonblock(child, &status) != 0) return;
        (void)sleep_ms(100);
    }
    (void)terminate_child(child);
    (void)waitpid(child, NULL);
}

static int run(const policy_t *policy)
{
    if (signal(SIGTERM, on_term) == (signal_handler_t)-1) return 1;
    net_interface_info_t info;
    if (net_get_info(&info)) {
        status(policy, "no-interface", 0);
        return 1;
    }
    if (policy->mode == MODE_BOOT && !info.ipv4.address) {
        status(policy, "no-boot-address", 0);
        return 1;
    }
    if (policy->mode == MODE_STATIC) {
        if (net_set_config(&policy->ipv4)) {
            status(policy, "invalid-static", 0);
            return 1;
        }
    } else if (policy->mode == MODE_BOOT && (policy->fields & 16)) {
        net_ipv4_config_t config = info.ipv4;
        config.dns = policy->ipv4.dns;
        if (net_set_config(&config)) return 1;
    } else if (policy->mode == MODE_DHCP) {
        net_ipv4_config_t empty = {0};
        if (net_set_config(&empty)) return 1;
    }
    (void)unlink(STATUS_DIR "/manual");
    int child = 0, manually_owned = 0, retry_ms = 0;
    while (!stopping) {
        if (net_get_info(&info)) break;
        if (policy->mode == MODE_DHCP) {
            int manual = open(STATUS_DIR "/manual", O_RDONLY, 0);
            if (manual >= 0) { close(manual); manually_owned = 1; }
            if (child > 0) {
                int result = waitpid_nonblock(child, NULL);
                if (result != 0) { child = 0; retry_ms = 3000; }
            }
            /* A static address set with netctl takes precedence until restart. */
            if (info.ipv4.address && !info.ipv4.lease_seconds) {
                manually_owned = 1;
                if (child > 0) { stop_child(child); child = 0; }
            }
            if (!manually_owned && !child && info.link_up) {
                if (retry_ms > 0) retry_ms -= 250;
                else {
                    child = launch_dhcp(policy);
                    retry_ms = child > 0 ? 3000 : 5000;
                }
            }
        }
        const char *state = manually_owned ? "manual" :
            !info.link_up ? "link-down" :
            policy->mode == MODE_DHCP && !info.ipv4.address ? "acquiring" :
            "configured";
        status(policy, state, child);
        (void)sleep_ms(250);
    }
    stop_child(child);
    status(policy, "stopped", 0);
    return 0;
}

int main(char *argv[])
{
    policy_t policy;
    if (argv && argv[0] && !strcmp(argv[0], "status") && !argv[1]) {
        char text[360];
        int fd = open(STATUS_FILE, O_RDONLY, 0);
        if (fd < 0) { dprintf(2, "netmanager: no status\n"); exit(1); }
        ssize_t n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n < 0) exit(1);
        text[n] = 0;
        printf("%s", text);
        exit(0);
    }
    if (argv && argv[0] && strcmp(argv[0], "check")) {
        dprintf(2, "usage: netmanager [check|status]\n");
        exit(2);
    }
    if (load_policy(&policy)) {
        status(&policy, "invalid-config", 0);
        dprintf(2, "netmanager: invalid configuration in %s\n", policy.source);
        exit(1);
    }
    if (argv && argv[0]) {
        printf("netmanager: %s mode=%s\n", policy.source, mode_name(policy.mode));
        exit(0);
    }
    exit(run(&policy));
}
