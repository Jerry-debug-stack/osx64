/* TinySSH uses stdin/stdout as its network stream.  Keep the upstream packet
 * code intact and remap only its read/write/poll calls to this adapter. */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include "sysapi.h"
#include "uconst.h"
#include "unet.h"
#include "transport.h"

static int connection = -1;
static unsigned char received[TCP_RECV_MAX];
static size_t received_length;
static size_t received_position;
static int ssh_errno;
static uint64_t deadline_ms;
static volatile int stop_requested;

void ssh_transport_stop(void)
{
    stop_requested = 1;
}

static uint64_t now_ms(void)
{
    utimespec_t now;
    if (clock_getmonotonic(&now) < 0)
        return UINT64_MAX;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int deadline_passed(void)
{
    return stop_requested || (deadline_ms && now_ms() >= deadline_ms);
}

int *__errno(void)
{
    return &ssh_errno;
}

int *__errno_location(void)
{
    return __errno();
}

void ssh_transport_set(int fd)
{
    connection = fd;
    received_length = received_position = 0;
    ssh_errno = 0;
    deadline_ms = 0;
}

void ssh_transport_deadline(uint32_t milliseconds)
{
    uint64_t now = now_ms();
    deadline_ms = !milliseconds ? 0 : now == UINT64_MAX ? 1 : now + milliseconds;
}

static ssize_t network_receive(void *buffer, size_t count, uint32_t timeout_ms)
{
    if (connection < 0 || !count) {
        errno = EINVAL;
        return -1;
    }
    if (deadline_passed()) {
        errno = ECONNRESET;
        return -1;
    }
    if (received_position < received_length) {
        size_t available = received_length - received_position;
        if (count > available)
            count = available;
        unsigned char *out = buffer;
        for (size_t i = 0; i < count; i++)
            out[i] = received[received_position + i];
        received_position += count;
        return (ssize_t)count;
    }
    if (count > TCP_RECV_MAX)
        count = TCP_RECV_MAX;
    int n = tcp_recv(connection, buffer, count, timeout_ms);
    if (n >= 0)
        return n;
    errno = n == NET_ERR_TIMEOUT ? EAGAIN : n == NET_ERR_INTERRUPTED ? EINTR : EIO;
    return -1;
}

ssize_t ssh_read(int fd, void *buffer, size_t count)
{
    if (fd == 0)
        return network_receive(buffer, count, 0);
    ssize_t n = read(fd, buffer, count);
    if (n >= 0)
        return n;
    errno = n == OS_ERR_INTERRUPTED ? EINTR : EIO;
    return -1;
}

ssize_t ssh_write(int fd, const void *buffer, size_t count)
{
    if (fd == 1) {
        if (connection < 0) {
            errno = EINVAL;
            return -1;
        }
        if (deadline_passed()) {
            errno = ECONNRESET;
            return -1;
        }
        if (!count)
            return 0;
        if (count > TCP_SEND_MAX)
            count = TCP_SEND_MAX;
        int n = tcp_send(connection, buffer, count, 1000);
        if (n >= 0)
            return n;
        errno = n == NET_ERR_TIMEOUT ? EAGAIN : n == NET_ERR_INTERRUPTED ? EINTR : EIO;
        return -1;
    }
    ssize_t n = write(fd, buffer, count);
    if (n >= 0)
        return n;
    errno = n == OS_ERR_INTERRUPTED ? EINTR : EIO;
    return -1;
}

int ssh_poll(struct pollfd *fds, unsigned long count, int timeout_ms)
{
    uint32_t elapsed = 0;
    for (;;) {
        if (deadline_passed()) {
            errno = ECONNRESET;
            return -1;
        }
        int ready = 0;
        for (unsigned long i = 0; i < count; i++) {
            fds[i].revents = 0;
            if (fds[i].fd == 1 && (fds[i].events & POLLOUT))
                fds[i].revents |= POLLOUT;
            if (fds[i].fd == 0 && (fds[i].events & POLLIN)) {
                if (received_position < received_length) {
                    fds[i].revents |= POLLIN;
                } else {
                    int n = tcp_recv(connection, received, sizeof received, 0);
                    if (n > 0) {
                        received_position = 0;
                        received_length = (size_t)n;
                        fds[i].revents |= POLLIN;
                    } else if (n == 0 || n == NET_ERR_FAILURE) {
                        fds[i].revents |= POLLHUP;
                    } else if (n == NET_ERR_INTERRUPTED) {
                        errno = EINTR;
                        return -1;
                    }
                }
            }
            if (fds[i].revents)
                ready++;
        }
        if (ready || timeout_ms == 0)
            return ready;
        if (timeout_ms > 0 && elapsed >= (uint32_t)timeout_ms)
            return 0;
        uint32_t pause = timeout_ms < 0 ? 10 : (uint32_t)timeout_ms - elapsed;
        if (pause > 50)
            pause = 50;
        if (sleep_ms(pause) < 0) {
            errno = EINTR;
            return -1;
        }
        elapsed += pause;
    }
}
