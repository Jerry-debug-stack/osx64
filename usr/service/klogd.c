#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

#define KLOG_PATH "/var/log/kernel.log"
#define KLOG_OLD_PATH "/var/log/kernel.log.1"
#define KLOG_MAX_BYTES (1024U * 1024U)

static int write_all(int fd, const char *buffer, size_t length)
{
    while (length) {
        ssize_t n = write(fd, buffer, length);
        if (n <= 0) return -1;
        buffer += n;
        length -= (size_t)n;
    }
    return 0;
}

static int open_log(void)
{
    (void)mkdir("/var", 0755);
    (void)mkdir("/var/log", 0755);
    return open(KLOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
}

int main(char *argv[])
{
    if (argv && argv[0]) exit(2);
    int input = open("/dev/kmsg", O_RDONLY | O_NONBLOCK, 0);
    if (input < 0) exit(1);
    int output = -1;
    char buffer[1024];
    ssize_t pending = 0;
    for (;;) {
        if (!pending) {
            pending = read(input, buffer, sizeof(buffer));
            if (pending == OS_ERR_AGAIN) {
                pending = 0;
                os_pollfd_t event = { .fd = input, .events = OS_POLLIN };
                if (os_poll(&event, 1, -1) < 0) break;
                continue;
            }
            if (pending < 0) break;
            if (!pending) continue;
        }

        if (output < 0) output = open_log();
        if (output >= 0) {
            stat_t st;
            if (fstat(output, &st) == 0 &&
                st.file_size + (uint64_t)pending > KLOG_MAX_BYTES) {
                close(output);
                output = -1;
                (void)unlink(KLOG_OLD_PATH);
                (void)rename(KLOG_PATH, KLOG_OLD_PATH);
                output = open_log();
            }
            if (output >= 0 && write_all(output, buffer, (size_t)pending)) {
                close(output);
                output = -1;
            } else if (output >= 0) {
                pending = 0;
            }
        }
        /* The kernel ring remains usable if the disk cannot accept logs.
         * Retry persistence later without recursively logging the failure. */
        if (output < 0) (void)sleep_ms(1000);
    }
    if (output >= 0) close(output);
    close(input);
    exit(1);
}
