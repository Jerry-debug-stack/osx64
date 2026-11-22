#include "sysapi.h"
#include "uprintf.h"

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[0][0] || argv[1]) {
        dprintf(2, "usage: sleep seconds\n");
        return 2;
    }
    unsigned seconds = 0;
    for (const char *p = argv[0]; *p; p++) {
        if (*p < '0' || *p > '9' || seconds > (86400U - (*p - '0')) / 10U) {
            dprintf(2, "sleep: seconds must be 0..86400\n");
            return 2;
        }
        seconds = seconds * 10U + (unsigned)(*p - '0');
    }
    for (unsigned i = 0; i < seconds; i++)
        if (sleep_ms(1000) < 0)
            return 1;
    return 0;
}
