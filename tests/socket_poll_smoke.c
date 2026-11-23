/* Standalone QEMU test program; deliberately not part of the main Makefile. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __os_sys_pty_getindex(int);
static void signal_seen(int number) { (void)number; }

static void fail(const char *step)
{
    printf("SOCKET_POLL_FAIL %s errno=%d\n", step, errno);
    exit(1);
}

static void require(int condition, const char *step)
{
    if (!condition) fail(step);
}

int main(int argc, char **argv)
{
    require(argc == 3, "args");
    struct sockaddr_in6 ipv6 = {.sin6_family = AF_INET6};
    require(sizeof(ipv6) == 28, "ipv6-placeholder-layout");
    errno = 0;
    require(socket(AF_INET6, SOCK_DGRAM, 0) == -1 &&
            errno == EAFNOSUPPORT, "ipv6-unavailable");
    errno = 0;
    require(inet_pton(AF_INET6, "::1", &ipv6.sin6_addr) == -1 &&
            errno == EAFNOSUPPORT, "ipv6-parser-unavailable");
    int pipefd[2];
    require(pipe(pipefd) == 0, "pipe");
    int regular = open("/run/os/bin/bash", O_RDONLY);
    require(regular >= 0, "regular-open");
    struct pollfd p[3] = {
        {pipefd[0], POLLIN, 0}, {pipefd[1], POLLOUT, 0},
        {regular, POLLIN, 0}
    };
    require(poll(p, 3, 0) == 2 && !p[0].revents &&
            (p[1].revents & POLLOUT) && (p[2].revents & POLLIN),
            "mixed-initial");
    require(poll(p, 1, 20) == 0, "poll-timeout");
    struct pollfd invalid[2] = {{-1, POLLIN, 0}, {63, POLLIN, 0}};
    require(poll(invalid, 2, 0) == 1 && !invalid[0].revents &&
            (invalid[1].revents & POLLNVAL), "poll-invalid");
    require(poll(NULL, 0, 10) == 0, "poll-empty");

    /* The child may publish data before the parent checks readiness, or
     * between that check and the wait. Both schedules must wake poll. */
    int trigger[2];
    require(pipe(trigger) == 0, "race-trigger-pipe");
    int race_child = fork();
    require(race_child >= 0, "race-fork");
    if (!race_child) {
        close(trigger[1]);
        for (int i = 0; i < 32; i++) {
            char token;
            if (read(trigger[0], &token, 1) != 1 ||
                write(pipefd[1], &token, 1) != 1) _exit(2);
        }
        _exit(0);
    }
    close(trigger[0]);
    for (int i = 0; i < 32; i++) {
        require(write(trigger[1], "r", 1) == 1, "race-trigger");
        require(poll(p, 1, 1000) == 1 && (p[0].revents & POLLIN),
                "race-poll");
        char token;
        require(read(pipefd[0], &token, 1) == 1 && token == 'r',
                "race-read");
    }
    close(trigger[1]);
    int race_status = 0;
    require(waitpid(race_child, &race_status, 0) == race_child &&
            race_status == 0, "race-child-reap");

    require(signal(SIGUSR1, signal_seen) != SIG_ERR, "signal-handler");
    int parent = getpid();
    int child = fork();
    require(child >= 0, "poll-fork");
    if (!child) {
        usleep(100000);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    errno = 0;
    require(poll(p, 1, 5000) < 0 && errno == EINTR,
            "poll-interrupted");
    require(waitpid(child, NULL, 0) == child, "poll-child-reap");
    require(write(pipefd[1], "p", 1) == 1, "pipe-write");
    require(poll(p, 3, 0) == 3 && (p[0].revents & POLLIN),
            "pipe-ready");
    char c = 0;
    require(read(pipefd[0], &c, 1) == 1 && c == 'p', "pipe-read");
    close(pipefd[1]);
    require(poll(p, 3, 0) >= 2 &&
            (p[0].revents & (POLLIN | POLLHUP)) ==
            (POLLIN | POLLHUP), "pipe-eof");
    close(pipefd[0]);
    close(regular);

    int master = open("/dev/ptmx", O_RDWR);
    require(master >= 0, "pty-master");
    int index = __os_sys_pty_getindex(master);
    require(index >= 9, "pty-index");
    char path[32];
    snprintf(path, sizeof path, "/dev/pty_s%d", index);
    int slave = open(path, O_RDWR);
    require(slave >= 0, "pty-slave");
    struct pollfd t = {slave, POLLIN, 0};
    require(poll(&t, 1, 0) == 0, "pty-empty");
    require(write(master, "q\n", 2) == 2, "pty-input");
    require(poll(&t, 1, 1000) == 1 && (t.revents & POLLIN),
            "pty-ready");
    require(read(slave, &c, 1) == 1 && c == 'q', "pty-read");
    require(read(slave, &c, 1) == 1 && c == '\n', "pty-newline");

    struct sockaddr_in host = {0};
    host.sin_family = AF_INET;
    require(inet_pton(AF_INET, "10.17.1.2", &host.sin_addr) == 1,
            "inet-pton");
    host.sin_port = htons((uint16_t)atoi(argv[1]));
    int async = socket(AF_INET, SOCK_STREAM, 0);
    require(async >= 0, "async-socket");
    require(fcntl(async, F_SETFL, O_NONBLOCK) == 0, "async-fcntl");
    require(connect(async, (struct sockaddr *)&host, sizeof host) < 0 &&
            errno == EINPROGRESS, "async-connect-start");
    struct pollfd net = {async, POLLOUT, 0};
    require(poll(&net, 1, 10000) == 1 &&
            (net.revents & (POLLOUT | POLLERR)), "async-connect-poll");
    int socket_error = -1;
    socklen_t error_length = sizeof socket_error;
    require(getsockopt(async, SOL_SOCKET, SO_ERROR, &socket_error,
                       &error_length) == 0 && !socket_error,
            "async-connect-result");
    close(async);

    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    require(tcp >= 0, "tcp-socket");
    require(connect(tcp, (struct sockaddr *)&host, sizeof host) == 0,
            "tcp-connect");
    child = fork();
    require(child >= 0, "socket-fork");
    if (!child) { close(tcp); _exit(0); }
    require(waitpid(child, NULL, 0) == child, "socket-child-reap");
    const char request[] = "GET /probe.txt HTTP/1.0\r\n\r\n";
    require(send(tcp, request, sizeof request - 1, 0) ==
            (ssize_t)(sizeof request - 1), "tcp-send");
    net = (struct pollfd){tcp, POLLIN, 0};
    require(poll(&net, 1, 10000) == 1 && (net.revents & POLLIN),
            "tcp-poll");
    char reply[1024];
    ssize_t received = recv(tcp, reply, sizeof reply - 1, 0);
    require(received > 0, "tcp-recv");
    reply[received] = 0;
    require(strstr(reply, "HTTP/1.0 200") != NULL, "tcp-http");
    close(tcp);

    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    require(udp >= 0, "udp-socket");
    host.sin_port = htons((uint16_t)atoi(argv[2]));
    require(sendto(udp, "udp-probe", 9, 0,
                   (struct sockaddr *)&host, sizeof host) == 9,
            "udp-send");
    net = (struct pollfd){udp, POLLIN, 0};
    require(poll(&net, 1, 10000) == 1 && (net.revents & POLLIN),
            "udp-poll");
    received = recvfrom(udp, reply, sizeof reply, 0, NULL, NULL);
    require(received == 9 && !memcmp(reply, "udp-probe", 9), "udp-recv");
    int mix_pipe[2];
    require(pipe(mix_pipe) == 0, "mixed-pipe");
    struct pollfd mixed[3] = {
        {mix_pipe[0], POLLIN, 0}, {udp, POLLIN, 0}, {slave, POLLIN, 0}
    };
    require(poll(mixed, 3, 0) == 0, "mixed-empty");
    require(write(mix_pipe[1], "m", 1) == 1, "mixed-pipe-write");
    require(poll(mixed, 3, 1000) == 1 &&
            (mixed[0].revents & POLLIN), "mixed-pipe-ready");
    require(write(master, "t\n", 2) == 2, "mixed-pty-write");
    require(poll(mixed, 3, 1000) == 2 &&
            (mixed[2].revents & POLLIN), "mixed-pty-ready");
    close(mix_pipe[0]);
    close(mix_pipe[1]);
    close(slave);
    close(master);
    close(udp);

    int reused_a = socket(AF_INET, SOCK_DGRAM, 0);
    int reused_b = socket(AF_INET, SOCK_DGRAM, 0);
    require(reused_a >= 0 && reused_b >= 0, "reuse-sockets");
    int enabled = 1;
    require(setsockopt(reused_a, SOL_SOCKET, SO_REUSEADDR,
                       &enabled, sizeof enabled) == 0 &&
            setsockopt(reused_b, SOL_SOCKET, SO_REUSEADDR,
                       &enabled, sizeof enabled) == 0,
            "reuse-option");
    struct sockaddr_in reused = {0};
    reused.sin_family = AF_INET;
    reused.sin_port = htons(18100);
    require(bind(reused_a, (struct sockaddr *)&reused, sizeof reused) == 0 &&
            bind(reused_b, (struct sockaddr *)&reused, sizeof reused) == 0,
            "reuse-bind");
    close(reused_a);
    close(reused_b);

    int timed = socket(AF_INET, SOCK_DGRAM, 0);
    require(timed >= 0, "timed-socket");
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
    require(setsockopt(timed, SOL_SOCKET, SO_RCVTIMEO,
                       &timeout, sizeof timeout) == 0, "timed-option");
    errno = 0;
    require(recv(timed, reply, sizeof reply, 0) < 0 && errno == EAGAIN,
            "timed-recv");
    require(fcntl(timed, F_SETFL, O_NONBLOCK) == 0, "udp-nonblock");
    errno = 0;
    require(recv(timed, reply, sizeof reply, 0) < 0 && errno == EAGAIN,
            "udp-nonblock-recv");
    close(timed);

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "listen-socket");
    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons(18080);
    require(bind(listener, (struct sockaddr *)&local, sizeof local) == 0,
            "listen-bind");
    int duplicate_bind = socket(AF_INET, SOCK_STREAM, 0);
    require(duplicate_bind >= 0, "duplicate-bind-socket");
    require(bind(duplicate_bind, (struct sockaddr *)&local, sizeof local) < 0 &&
            errno == EADDRINUSE, "bind-reservation");
    close(duplicate_bind);
    require(listen(listener, 4) == 0, "listen-start");
    net = (struct pollfd){listener, POLLIN, 0};
    puts("LISTEN_READY");
    fflush(stdout);
    require(poll(&net, 1, 15000) == 1 && (net.revents & POLLIN),
            "listen-poll");
    struct sockaddr_in remote;
    socklen_t remote_size = sizeof remote;
    int accepted = accept(listener, (struct sockaddr *)&remote, &remote_size);
    require(accepted >= 0 && remote_size == sizeof remote, "accept");
    int duplicate = dup(accepted);
    require(duplicate >= 0, "accept-dup");
    close(accepted);
    received = read(duplicate, reply, sizeof reply);
    require(received == 4 && !memcmp(reply, "ping", 4), "accept-read");
    require(write(duplicate, "pong", 4) == 4, "accept-write");
    close(duplicate);
    close(listener);
    puts("SOCKET_POLL_PASS");
    return 0;
}
