#include "sysapi.h"
#include "uprintf.h"

static int parse_ip(const char *text, uint32_t *value)
{
    if (!text || !value) return -1;
    uint32_t octet[4] = {0};
    int part = 0, digits = 0;
    for (const char *at = text; *at; at++) {
        if (*at == '.') {
            if (!digits || part == 3) return -1;
            part++;
            digits = 0;
        } else if (*at >= '0' && *at <= '9') {
            if (++digits > 3) return -1;
            octet[part] = octet[part] * 10 + *at - '0';
            if (octet[part] > 255) return -1;
        } else {
            return -1;
        }
    }
    if (part != 3 || !digits || !octet[0] || octet[0] == 127 ||
        octet[0] >= 224)
        return -1;
    *value = (octet[0] << 24) | (octet[1] << 16) |
             (octet[2] << 8) | octet[3];
    return 0;
}

int main(char *argv[])
{
    uint32_t destination;
    if (!argv || !argv[0] || argv[1] || parse_ip(argv[0], &destination)) {
        printf("usage: ping IPv4-address\n");
        exit(1);
    }
    int failed = 0;
    for (int n = 0; n < 4; n++) {
        int result = net_ping(destination, 2000);
        if (result >= 0)
            printf("reply from %s: time=%d ms\n", argv[0], result);
        else {
            printf("no reply from %s (error %d)\n", argv[0], result);
            failed++;
        }
    }
    exit(failed ? 1 : 0);
}
