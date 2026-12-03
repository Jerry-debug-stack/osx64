/* Per-interface policy owner. DHCP children report leases through /run; only
 * this process replaces kernel interface configurations. */
#include "network_control.h"
#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uprintf.h"
#include "ustring.h"
#include "usignal.h"
#include "dirent_iter.h"

#define IF_LIMIT NET_IF_COUNT_CAP
#define LOCAL_INTERFACES "/etc/network/interfaces"
#define LEGACY_LOCAL_CONFIG "/etc/network/ethernet.conf"
#define STATUS_FILE NET_RUN_DIR "/status"

enum mode { MODE_DHCP, MODE_BOOT, MODE_STATIC, MODE_OFF };
typedef struct policy {
    /* Stable interface identity and the configured source of addresses. */
    uint32_t ifindex;
    enum mode mode;
    net_if_config_t static_config;
    net_if_config_t boot_config;
    /* Runtime lease and route preference. */
    net_ipv4_config_t lease;
    uint64_t lease_started_ms;
    uint32_t metric, gateway, dns_override;
    int gateway_set, dns_set, has_lease, child, retry_ms;
    /* Last observed link and persistent configuration source. */
    int last_link;
    char source[160];
} policy_t;

static policy_t policies[IF_LIMIT];
static unsigned policy_count;
static char session[40];
static volatile int stopping;

static void on_term(int signum)
{
    (void)signum;
    stopping = 1;
}

static uint64_t monotonic_ms(void)
{
    utimespec_t now;
    if (clock_getmonotonic(&now))
        return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int parse_ip(const char *text, uint32_t *out)
{
    uint32_t p[4] = {0};
    int field = 0, digits = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text == '.') {
            if (!digits || field == 3)
                return -1;
            field++;
            digits = 0;
        } else if (*text >= '0' && *text <= '9') {
            if (++digits > 3)
                return -1;
            p[field] = p[field] * 10 + *text - '0';
            if (p[field] > 255)
                return -1;
        } else
            return -1;
    }
    if (field != 3 || !digits)
        return -1;
    *out = p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
    return 0;
}

static int parse_uint(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    if (!text || !*text)
        return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > (UINT32_MAX - (*text - '0')) / 10)
            return -1;
        value = value * 10 + *text - '0';
    }
    *out = value;
    return 0;
}

static int parse_cidr(char *text, uint32_t *address, uint32_t *mask)
{
    char *slash = strchr(text, '/');
    if (!slash) {
        *mask = 0;
        return parse_ip(text, address);
    }
    *slash++ = 0;
    uint32_t bits;
    if (parse_ip(text, address))
        return -1;
    if (strchr(slash, '.'))
        return parse_ip(slash, mask);
    if (parse_uint(slash, &bits) || bits > 32)
        return -1;
    *mask = bits ? 0xffffffffU << (32 - bits) : 0;
    return 0;
}

static void ip_text(char *out, size_t size, uint32_t ip)
{
    u_format(out, size, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

static void mac_name(char *out, const uint8_t mac[6])
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 6; i++) {
        out[i * 3] = hex[mac[i] >> 4];
        out[i * 3 + 1] = hex[mac[i] & 15];
        out[i * 3 + 2] = i == 5 ? 0 : '-';
    }
}

/* Route=PREFIX,GATEWAY,METRIC. A zero gateway marks an on-link route. */
static int parse_route(char *value, net_if_route_t *route)
{
    char *gateway = strchr(value, ',');
    if (!gateway)
        return -1;
    *gateway++ = 0;
    char *metric = strchr(gateway, ',');
    if (!metric)
        return -1;
    *metric++ = 0;
    if (parse_cidr(value, &route->network, &route->netmask) || parse_ip(gateway, &route->gateway) ||
        parse_uint(metric, &route->metric) || (route->network & ~route->netmask))
        return -1;
    return 0;
}

static int parse_file(int fd, policy_t *policy)
{
    char data[4096], extra;
    ssize_t n = read(fd, data, sizeof(data) - 1);
    ssize_t more = n >= 0 ? read(fd, &extra, 1) : -1;
    close(fd);
    if (n < 0 || more != 0)
        return -1;
    data[n] = 0;
    int mode_seen = 0, gateway_seen = 0, dns_seen = 0, metric_seen = 0;
    int netmask_seen = 0;
    uint32_t netmask_override = 0;
    for (char *line = data; *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        else
            next = line + strlen(line);
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r')
            line[--len] = 0;
        if (*line && *line != '#') {
            char *value = strchr(line, '=');
            if (!value || value == line || !value[1])
                return -1;
            *value++ = 0;
            if (!strcmp(line, "Mode")) {
                if (mode_seen++)
                    return -1;
                if (!strcmp(value, "dhcp"))
                    policy->mode = MODE_DHCP;
                else if (!strcmp(value, "boot"))
                    policy->mode = MODE_BOOT;
                else if (!strcmp(value, "static"))
                    policy->mode = MODE_STATIC;
                else if (!strcmp(value, "off"))
                    policy->mode = MODE_OFF;
                else
                    return -1;
            } else if (!strcmp(line, "Address")) {
                if (policy->static_config.address_count == NET_IF_ADDRESS_CAP)
                    return -1;
                net_if_address_t *addr =
                    &policy->static_config.addresses[policy->static_config.address_count++];
                if (parse_cidr(value, &addr->address, &addr->netmask))
                    return -1;
            } else if (!strcmp(line, "Netmask")) {
                if (netmask_seen++ || parse_ip(value, &netmask_override))
                    return -1;
            } else if (!strcmp(line, "Gateway")) {
                if (gateway_seen++ || parse_ip(value, &policy->gateway))
                    return -1;
                policy->gateway_set = 1;
            } else if (!strcmp(line, "DNS")) {
                if (dns_seen++ || parse_ip(value, &policy->dns_override))
                    return -1;
                policy->dns_set = 1;
            } else if (!strcmp(line, "Metric")) {
                if (metric_seen++ || parse_uint(value, &policy->metric))
                    return -1;
            } else if (!strcmp(line, "Route")) {
                if (policy->static_config.route_count == NET_IF_ROUTE_CAP ||
                    parse_route(value,
                                &policy->static_config.routes[policy->static_config.route_count]))
                    return -1;
                policy->static_config.route_count++;
            } else
                return -1;
        }
        line = next;
    }
    if (netmask_seen) {
        if (!policy->static_config.address_count)
            return -1;
        policy->static_config.addresses[0].netmask = netmask_override;
    }
    if ((policy->mode == MODE_STATIC && !policy->static_config.address_count) ||
        (policy->mode == MODE_DHCP && policy->static_config.address_count >= NET_IF_ADDRESS_CAP) ||
        (policy->mode == MODE_BOOT && policy->ifindex != 1) ||
        (policy->mode == MODE_OFF && (policy->static_config.address_count ||
                                      policy->static_config.route_count || policy->gateway_set)))
        return -1;
    for (unsigned i = 0; i < policy->static_config.address_count; i++)
        if (!policy->static_config.addresses[i].address ||
            !policy->static_config.addresses[i].netmask)
            return -1;
    if (policy->gateway_set && policy->static_config.route_count == NET_IF_ROUTE_CAP)
        return -1;
    return 0;
}

static int load_policy(policy_t *policy, const net_if_info_t *info)
{
    memset(policy, 0, sizeof(*policy));
    policy->ifindex = info->ifindex;
    policy->mode = MODE_DHCP;
    policy->metric = 100 + info->ifindex;
    policy->last_link = -1;
    policy->boot_config = info->config;
    strcpy(policy->source, "builtin");
    const char *root = getenv("OS_ROOT");
    char path[160];
    if (root && u_format(path, sizeof(path), "%s/etc/network/default.conf", root) < sizeof(path)) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW, 0);
        if (fd >= 0) {
            strcpy(policy->source, path);
            if (parse_file(fd, policy))
                return -1;
        }
    }
    char mac[18];
    mac_name(mac, info->mac);
    if (u_format(path, sizeof(path), "%s/%s.conf", LOCAL_INTERFACES, mac) >= sizeof(path))
        return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW, 0);
    if (fd < 0 && info->ifindex == 1) {
        net_if_info_t second;
        if (net_if_get(2, &second) == OS_ERR_NOT_FOUND) {
            fd = open(LEGACY_LOCAL_CONFIG, O_RDONLY | O_NOFOLLOW, 0);
            if (fd >= 0)
                strcpy(path, LEGACY_LOCAL_CONFIG);
        }
    }
    if (fd >= 0) {
        net_if_config_t boot = policy->boot_config;
        uint32_t ifindex = policy->ifindex;
        memset(policy, 0, sizeof(*policy));
        policy->boot_config = boot;
        policy->ifindex = ifindex;
        policy->mode = MODE_DHCP;
        policy->metric = 100 + ifindex;
        policy->last_link = -1;
        strcpy(policy->source, path);
        if (parse_file(fd, policy))
            return -1;
    }
    return 0;
}

static int compose(const policy_t *policy, net_if_config_t *out)
{
    *out = (net_if_config_t){0};
    if (policy->mode == MODE_OFF)
        return 0;
    if (policy->mode == MODE_BOOT)
        *out = policy->boot_config;
    if (policy->mode == MODE_DHCP && policy->has_lease) {
        out->addresses[out->address_count++] =
            (net_if_address_t){.address = policy->lease.address,
                               .netmask = policy->lease.netmask,
                               .lease_seconds = policy->lease.lease_seconds};
        if (policy->lease.gateway)
            out->routes[out->route_count++] = (net_if_route_t){.network = 0,
                                                               .netmask = 0,
                                                               .gateway = policy->lease.gateway,
                                                               .metric = policy->metric};
        out->dns = policy->lease.dns;
    }
    for (unsigned i = 0; i < policy->static_config.address_count; i++) {
        if (out->address_count == NET_IF_ADDRESS_CAP)
            return OS_ERR_TOO_LARGE;
        out->addresses[out->address_count++] = policy->static_config.addresses[i];
    }
    if (out->address_count) {
        for (unsigned i = 0; i < policy->static_config.route_count; i++) {
            if (out->route_count == NET_IF_ROUTE_CAP)
                return OS_ERR_TOO_LARGE;
            out->routes[out->route_count++] = policy->static_config.routes[i];
        }
        if (policy->gateway_set) {
            if (out->route_count == NET_IF_ROUTE_CAP)
                return OS_ERR_TOO_LARGE;
            out->routes[out->route_count++] =
                (net_if_route_t){.gateway = policy->gateway, .metric = policy->metric};
        }
    }
    if (policy->dns_set && out->address_count)
        out->dns = policy->dns_override;
    return 0;
}

static int apply(const policy_t *policy)
{
    net_if_config_t config;
    int error = compose(policy, &config);
    return error ? error : net_if_replace(policy->ifindex, &config);
}

static const char *mode_name(enum mode mode)
{
    return mode == MODE_DHCP     ? "dhcp"
           : mode == MODE_BOOT   ? "boot"
           : mode == MODE_STATIC ? "static"
                                 : "off";
}

static void update_resolver(void)
{
    uint32_t dns = 0, metric = UINT32_MAX;
    for (unsigned i = 0; i < policy_count; i++) {
        policy_t *policy = &policies[i];
        net_if_info_t info;
        net_if_config_t config;
        if (net_if_get(policy->ifindex, &info) || !info.link_up || compose(policy, &config))
            continue;
        for (unsigned r = 0; r < config.route_count; r++)
            if (!config.routes[r].network && !config.routes[r].netmask &&
                config.routes[r].metric < metric) {
                metric = config.routes[r].metric;
                dns = config.dns;
            }
    }
    if (!dns) {
        unlink(NET_RESOLVER_FILE);
        return;
    }
    char value[32];
    ip_text(value, sizeof(value), dns);
    size_t len = strlen(value);
    value[len++] = '\n';
    int fd = open(NET_RESOLVER_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    int ok = write(fd, value, len) == (ssize_t)len;
    if (close(fd) < 0)
        ok = 0;
    if (!ok)
        unlink(NET_RESOLVER_FILE);
}

static void write_status(void)
{
    char data[2048];
    size_t used = 0;
    for (unsigned i = 0; i < policy_count; i++) {
        policy_t *policy = &policies[i];
        net_if_info_t info;
        if (net_if_get(policy->ifindex, &info))
            continue;
        char mac[18], address[20];
        mac_name(mac, info.mac);
        ip_text(address, sizeof(address),
                info.config.address_count ? info.config.addresses[0].address : 0);
        unsigned n = u_format(data + used, sizeof(data) - used,
                              "eth%u mac=%s mode=%s link=%s address=%s dhcp_pid=%d source=%s\n",
                              policy->ifindex - 1, mac, mode_name(policy->mode),
                              info.link_up ? "up" : "down", address, policy->child, policy->source);
        used += n;
        if (used >= sizeof(data) - 160)
            break;
    }
    int fd = open(STATUS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    int ok = write(fd, data, used) == (ssize_t)used;
    if (close(fd) < 0)
        ok = 0;
    if (!ok)
        unlink(STATUS_FILE);
}

static int launch_dhcp(policy_t *policy)
{
    const char *root = getenv("OS_ROOT");
    char path[160], index[16], dns[20];
    if (!root || u_format(path, sizeof(path), "%s/bin/dhcp", root) >= sizeof(path))
        return -1;
    u_format(index, sizeof(index), "%u", policy->ifindex);
    ip_text(dns, sizeof(dns), policy->dns_override);
    int pid = fork();
    if (pid != 0)
        return pid;
    char *args[] = {path, "--managed", index, NULL, NULL};
    if (policy->dns_set)
        args[3] = dns;
    char *env[] = {NULL};
    execve(path, args, env);
    exit(127);
}

static void stop_child(policy_t *policy)
{
    int child = policy->child;
    policy->child = 0;
    if (child <= 0)
        return;
    (void)kill(child, SIGTERM);
    for (unsigned i = 0; i < 50; i++) {
        int status;
        if (waitpid_nonblock(child, &status) != 0)
            return;
        (void)sleep_ms(100);
    }
    (void)terminate_child(child);
    (void)waitpid(child, NULL);
}

static int same_address(net_if_address_t a, net_if_address_t b)
{
    return a.address == b.address && a.netmask == b.netmask;
}

static int same_route(net_if_route_t a, net_if_route_t b)
{
    return a.network == b.network && a.netmask == b.netmask && a.gateway == b.gateway &&
           a.metric == b.metric;
}

static int handle_request(const net_request_t *request)
{
    if (request->magic != NET_CONTROL_MAGIC || !request->ifindex || request->ifindex > policy_count)
        return OS_ERR_INVALID;
    policy_t *policy = &policies[request->ifindex - 1];
    policy_t next = *policy;
    net_if_config_t *config = &next.static_config;
    int error = 0;
    switch (request->operation) {
        case NET_REQ_ADDR_ADD:
            if (next.mode == MODE_OFF)
                next.mode = MODE_STATIC;
            if (config->address_count == NET_IF_ADDRESS_CAP)
                return OS_ERR_TOO_LARGE;
            for (unsigned i = 0; i < config->address_count; i++)
                if (config->addresses[i].address == request->address.address)
                    return OS_ERR_ADDR_IN_USE;
            config->addresses[config->address_count++] = request->address;
            break;
        case NET_REQ_ADDR_DEL: {
            unsigned i = 0;
            while (i < config->address_count &&
                   !same_address(config->addresses[i], request->address))
                i++;
            if (i == config->address_count)
                return OS_ERR_NOT_FOUND;
            for (; i + 1 < config->address_count; i++)
                config->addresses[i] = config->addresses[i + 1];
            config->address_count--;
            break;
        }
        case NET_REQ_ROUTE_ADD:
            if (config->route_count == NET_IF_ROUTE_CAP)
                return OS_ERR_TOO_LARGE;
            for (unsigned i = 0; i < config->route_count; i++)
                if (same_route(config->routes[i], request->route))
                    return OS_ERR_EXISTS;
            config->routes[config->route_count++] = request->route;
            break;
        case NET_REQ_ROUTE_DEL: {
            unsigned i = 0;
            while (i < config->route_count && !same_route(config->routes[i], request->route))
                i++;
            if (i == config->route_count)
                return OS_ERR_NOT_FOUND;
            for (; i + 1 < config->route_count; i++)
                config->routes[i] = config->routes[i + 1];
            config->route_count--;
            break;
        }
        case NET_REQ_DHCP_ON:
            next.mode = MODE_DHCP;
            next.has_lease = 0;
            break;
        case NET_REQ_DHCP_OFF:
            next.mode = MODE_STATIC;
            next.has_lease = 0;
            break;
        case NET_REQ_DHCP_LEASE:
            if (policy->mode != MODE_DHCP || request->sender_pid != (uint32_t)policy->child ||
                !request->lease.address || !request->lease.netmask || !request->lease.lease_seconds)
                return OS_ERR_NOT_PERMITTED;
            next.lease = request->lease;
            next.lease_started_ms = monotonic_ms();
            next.has_lease = 1;
            break;
        case NET_REQ_DHCP_EXPIRE:
            if (policy->mode != MODE_DHCP || request->sender_pid != (uint32_t)policy->child)
                return OS_ERR_NOT_PERMITTED;
            next.has_lease = 0;
            break;
        case NET_REQ_STATIC_SET:
            next.mode = MODE_STATIC;
            next.has_lease = 0;
            next.static_config = (net_if_config_t){0};
            next.static_config.address_count = 1;
            next.static_config.addresses[0] = (net_if_address_t){.address = request->lease.address,
                                                                 .netmask = request->lease.netmask};
            next.gateway_set = request->lease.gateway != 0;
            next.gateway = request->lease.gateway;
            next.dns_set = request->lease.dns != 0;
            next.dns_override = request->lease.dns;
            break;
        case NET_REQ_CLEAR:
            next.mode = MODE_OFF;
            next.has_lease = 0;
            next.static_config = (net_if_config_t){0};
            next.gateway_set = next.dns_set = 0;
            break;
        default:
            return OS_ERR_INVALID;
    }
    error = apply(&next);
    if (error)
        return error;
    *policy = next;
    if (request->operation == NET_REQ_DHCP_OFF || request->operation == NET_REQ_STATIC_SET ||
        request->operation == NET_REQ_CLEAR)
        stop_child(policy);
    update_resolver();
    write_status();
    return 0;
}

static void clear_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return;
    dirent_iter_t iter;
    dirent_iter_init(&iter, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iter))) {
        if (entry->d_name[0] == '.')
            continue;
        char name[180];
        if (u_format(name, sizeof(name), "%s/%s", path, entry->d_name) < sizeof(name))
            unlink(name);
    }
    close(fd);
}

static void publish_reply(const char *name, int result)
{
    char path[180], temporary[180];
    if (u_format(path, sizeof(path), "%s/%s", NET_RESPONSES_DIR, name) >= sizeof(path) ||
        u_format(temporary, sizeof(temporary), "%s/.%s", NET_RESPONSES_DIR, name) >=
            sizeof(temporary))
        return;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return;
    int ok = write(fd, (const char *)&result, sizeof(result)) == sizeof(result);
    if (close(fd) < 0)
        ok = 0;
    if (ok)
        (void)rename(temporary, path);
    else
        unlink(temporary);
}

static void poll_requests(void)
{
    int fd = open(NET_REQUESTS_DIR, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return;
    dirent_iter_t iter;
    dirent_iter_init(&iter, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iter))) {
        if (entry->d_name[0] == '.' || strncmp(entry->d_name, session, strlen(session)) ||
            entry->d_name[strlen(session)] != '-')
            continue;
        char path[180];
        if (u_format(path, sizeof(path), "%s/%s", NET_REQUESTS_DIR, entry->d_name) >= sizeof(path))
            continue;
        net_request_t request;
        int input = open(path, O_RDONLY, 0);
        int result = OS_ERR_BAD_FORMAT;
        if (input >= 0) {
            char extra;
            ssize_t size = read(input, (char *)&request, sizeof(request));
            ssize_t remaining = read(input, &extra, 1);
            close(input);
            if (size == sizeof(request) && remaining == 0)
                result = handle_request(&request);
        }
        unlink(path);
        publish_reply(entry->d_name, result);
    }
    close(fd);
}

static int ensure_dir(const char *path, int mode)
{
    if (!mkdir(path, mode))
        return 0;
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return -1;
    return close(fd);
}

static int init_runtime(void)
{
    if (ensure_dir("/etc", 0755) || ensure_dir("/etc/network", 0755) ||
        ensure_dir(LOCAL_INTERFACES, 0755))
        return -1;
    if (ensure_dir(NET_RUN_DIR, 0755) || ensure_dir(NET_REQUESTS_DIR, 0700) ||
        ensure_dir(NET_RESPONSES_DIR, 0700))
        return -1;
    clear_dir(NET_REQUESTS_DIR);
    clear_dir(NET_RESPONSES_DIR);
    u_format(session, sizeof(session), "%x%x", (uint32_t)time(), (unsigned)getpid());
    char text[48];
    unsigned n = u_format(text, sizeof(text), "%s\n", session);
    int fd = open(NET_SESSION_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    int ok = write(fd, text, n) == n;
    if (close(fd) < 0)
        ok = 0;
    return ok ? 0 : -1;
}

static int show_status(void)
{
    int fd = open(STATUS_FILE, O_RDONLY, 0);
    if (fd < 0)
        return 1;
    char text[2048];
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n < 0)
        return 1;
    text[n] = 0;
    printf("%s", text);
    return 0;
}

int main(char *argv[])
{
    if (argv && argv[0] && !strcmp(argv[0], "status") && !argv[1])
        exit(show_status());
    int check = argv && argv[0] && !strcmp(argv[0], "check") && !argv[1];
    if (argv && argv[0] && !check) {
        dprintf(2, "usage: netmanager [check|status]\n");
        exit(2);
    }
    for (uint32_t index = 1; index <= IF_LIMIT; index++) {
        net_if_info_t info;
        int result = net_if_get(index, &info);
        if (result == OS_ERR_NOT_FOUND)
            break;
        if (result || load_policy(&policies[policy_count], &info)) {
            dprintf(2, "netmanager: invalid interface configuration\n");
            exit(1);
        }
        policy_count++;
    }
    if (check) {
        for (unsigned i = 0; i < policy_count; i++)
            printf("eth%u: %s mode=%s\n", i, policies[i].source, mode_name(policies[i].mode));
        exit(0);
    }
    if (signal(SIGTERM, on_term) == (signal_handler_t)-1 || init_runtime())
        exit(1);
    for (unsigned i = 0; i < policy_count; i++) {
        if (apply(&policies[i]))
            dprintf(2, "netmanager: eth%u configuration failed\n", i);
    }
    update_resolver();
    write_status();
    while (!stopping) {
        poll_requests();
        for (unsigned i = 0; i < policy_count; i++) {
            policy_t *policy = &policies[i];
            net_if_info_t info;
            if (net_if_get(policy->ifindex, &info))
                continue;
            if (policy->mode == MODE_DHCP && policy->has_lease &&
                policy->lease.lease_seconds != UINT32_MAX) {
                uint64_t now = monotonic_ms();
                if (now >= policy->lease_started_ms &&
                    now - policy->lease_started_ms >=
                        (uint64_t)policy->lease.lease_seconds * 1000) {
                    policy->has_lease = 0;
                    (void)apply(policy);
                    update_resolver();
                    write_status();
                }
            }
            if (policy->last_link != (int)info.link_up) {
                policy->last_link = info.link_up;
                if (!info.link_up && policy->mode == MODE_DHCP) {
                    stop_child(policy);
                    policy->has_lease = 0;
                    (void)apply(policy);
                }
                update_resolver();
                write_status();
            }
            if (policy->child > 0 && waitpid_nonblock(policy->child, NULL) != 0) {
                policy->child = 0;
                policy->retry_ms = 3000;
            }
            if (policy->mode == MODE_DHCP && info.link_up && !policy->child) {
                if (policy->retry_ms > 0)
                    policy->retry_ms -= 250;
                else {
                    policy->child = launch_dhcp(policy);
                    policy->retry_ms = policy->child > 0 ? 3000 : 5000;
                    write_status();
                }
            }
        }
        (void)sleep_ms(250);
    }
    for (unsigned i = 0; i < policy_count; i++)
        stop_child(&policies[i]);
    unlink(NET_SESSION_FILE);
    write_status();
    return 0;
}
