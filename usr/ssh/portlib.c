/* Platform side of TinySSH's fatal-error and diagnostic interface. */
#include "sysapi.h"
#include "uio.h"
#include "vendor/tinyssh/global.h"
#include "vendor/tinyssh/packet.h"
#include "vendor/tinyssh/sshcrypto.h"
#include "vendor/tinyssh/purge.h"
#include "vendor/tinyssh/log.h"
#include "channel_port.h"

unsigned char global_bspace1[GLOBAL_BSIZE];
unsigned char global_bspace2[GLOBAL_BSIZE];
int loglevel = 1;

void log_init(int level, const char *name, int line, int syslog)
{
    (void)name;
    (void)line;
    (void)syslog;
    loglevel = level;
}

char *log_string(void)
{
    return "osx64";
}

void log_9_(int level, int ignoreerrno, const char *file, unsigned long long line, const char *a,
            const char *b, const char *c, const char *d, const char *e, const char *f,
            const char *g, const char *h, const char *i)
{
    (void)ignoreerrno;
    (void)file;
    (void)line;
    if (level > loglevel)
        return;
    const char *parts[9] = {a, b, c, d, e, f, g, h, i};
    u_write_all(2, "sshd: ", 6);
    for (int n = 0; n < 9 && parts[n]; n++) {
        const char *p = parts[n];
        size_t len = 0;
        while (p[len])
            len++;
        u_write_all(2, p, len);
    }
    u_write_all(2, "\n", 1);
}

void global_init(void)
{
    packet_init();
    sshcrypto_init();
}

void global_purge(void)
{
    packet_purge();
    sshcrypto_purge();
    purge(global_bspace1, sizeof global_bspace1);
    purge(global_bspace2, sizeof global_bspace2);
}

__attribute__((noreturn)) void global_die(int code)
{
    int cleanup_result = ssh_channel_cleanup();
    global_purge();
    exit(cleanup_result < 0 ? 112 : code);
}
