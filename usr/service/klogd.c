#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"

#define KLOG_PATH "/var/log/kernel.log"
#define KLOG_OLD_PATH "/var/log/kernel.log.1"
#define KLOG_CURSOR "/run/klogd.cursor"
#define KLOG_CURSOR_TEMP "/run/klogd.cursor.tmp"
#define KLOG_MAX_BYTES (1024U * 1024U)

static int write_all(int fd, const char *buffer, size_t length)
{
    while (length) {
        ssize_t n = write(fd, buffer, length);
        if (n <= 0)
            return -1;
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

static uint64_t parse_sequence(const char *text, size_t length)
{
    uint64_t value = 0;
    size_t i = 0;
    while (i < length && text[i] >= '0' && text[i] <= '9') {
        uint32_t digit = (uint32_t)(text[i++] - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return 0;
        value = value * 10 + digit;
    }
    return i && i < length && (text[i] == ' ' || text[i] == '\n') ? value : 0;
}

static uint64_t saved_sequence(void)
{
    int fd = open(KLOG_CURSOR, O_RDONLY, 0);
    if (fd < 0)
        return 0;
    char text[32];
    ssize_t length = read(fd, text, sizeof(text));
    close(fd);
    return length > 0 ? parse_sequence(text, (size_t)length) : 0;
}

static void save_sequence(uint64_t sequence)
{
    char text[32];
    int length = u_format(text, sizeof(text), "%lu\n", sequence);
    if (length <= 0 || length >= (int)sizeof(text))
        return;
    int fd = open(KLOG_CURSOR_TEMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    int result = write_all(fd, text, (size_t)length);
    close(fd);
    if (!result)
        (void)rename(KLOG_CURSOR_TEMP, KLOG_CURSOR);
}

int main(char *argv[])
{
    if (argv && argv[0])
        exit(2);
    int input = open("/dev/kmsg", O_RDONLY | O_NONBLOCK, 0);
    if (input < 0)
        exit(1);
    int output = -1;
    char buffer[1024];
    ssize_t pending = 0;
    size_t pending_offset = 0;
    uint64_t pending_sequence = 0;
    uint64_t last_sequence = saved_sequence();
    for (;;) {
        if (!pending) {
            pending = read(input, buffer, sizeof(buffer));
            if (pending == OS_ERR_AGAIN) {
                pending = 0;
                os_pollfd_t event = {.fd = input, .events = OS_POLLIN};
                int result = os_poll(&event, 1, -1);
                if (result == OS_ERR_INTERRUPTED)
                    continue;
                if (result < 0 || (event.revents & (OS_POLLERR | OS_POLLNVAL)))
                    break;
                continue;
            }
            if (pending < 0)
                break;
            if (!pending)
                continue;
            pending_offset = 0;
            pending_sequence = parse_sequence(buffer, (size_t)pending);
            if (pending_sequence && pending_sequence <= last_sequence) {
                pending = 0;
                continue;
            }
        }

        if (output < 0)
            output = open_log();
        if (output >= 0) {
            stat_t st;
            if (!pending_offset && fstat(output, &st) == 0 &&
                st.file_size + (uint64_t)pending > KLOG_MAX_BYTES) {
                close(output);
                output = -1;
                (void)unlink(KLOG_OLD_PATH);
                (void)rename(KLOG_PATH, KLOG_OLD_PATH);
                output = open_log();
            }
            if (output >= 0) {
                ssize_t written =
                    write(output, buffer + pending_offset, (size_t)pending - pending_offset);
                if (written > 0)
                    pending_offset += (size_t)written;
                else {
                    close(output);
                    output = -1;
                }
            }
            if (output >= 0 && pending_offset == (size_t)pending) {
                if (pending_sequence) {
                    last_sequence = pending_sequence;
                    save_sequence(last_sequence);
                }
                pending = 0;
            }
        }
        /* The kernel ring remains usable if the disk cannot accept logs.
         * Retry persistence later without recursively logging the failure. */
        if (output < 0)
            (void)sleep_ms(1000);
    }
    if (output >= 0)
        close(output);
    close(input);
    exit(1);
}
