/* One-account SSH server with a bounded set of independent PTY sessions. */
#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "usignal.h"
#include "transport.h"
#include "vendor/tinyssh/buf.h"
#include "vendor/tinyssh/global.h"
#include "vendor/tinyssh/packet.h"
#include "vendor/tinyssh/sshcrypto.h"
#include "vendor/tinyssh/ssh.h"
#include "vendor/tinyssh/channel.h"
#include "vendor/tinyssh/log.h"
#include "vendor/tinyssh/purge.h"
#include "channel_port.h"

#define SSH_KEY_DIR "/etc/ssh"
#define SSH_PUBLIC_KEY SSH_KEY_DIR "/ed25519.pk"
#define SSH_HANDSHAKE_TIMEOUT_MS 60000
#define SSH_MAX_SESSIONS 8

static struct buf message = {global_bspace1, 0, GLOBAL_BSIZE};
static struct buf scratch = {global_bspace2, 0, GLOBAL_BSIZE};
static volatile int stop_requested;

static void stop_service(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
    ssh_transport_stop();
}

static int load_host_public_key(void)
{
    int fd = open(SSH_PUBLIC_KEY, O_RDONLY | O_NOFOLLOW, 0);
    stat_t st;
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.mode) || sshcrypto_keys[0].sign_publickeybytes <= 0 ||
        st.file_size != (uint64_t)sshcrypto_keys[0].sign_publickeybytes) {
        close(fd);
        return -1;
    }
    size_t count = 0;
    while (count < (size_t)sshcrypto_keys[0].sign_publickeybytes) {
        ssize_t n = read(fd, (char *)sshcrypto_keys[0].sign_publickey + count,
                         (size_t)sshcrypto_keys[0].sign_publickeybytes - count);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        count += (size_t)n;
    }
    close(fd);
    return 0;
}

static void enable_crypto(void)
{
    sshcrypto_keys[0].sign_flagserver = sshcrypto_TYPENEWCRYPTO;
    sshcrypto_keys[0].sign_flagclient = sshcrypto_TYPENEWCRYPTO;
    for (int i = 0; sshcrypto_kexs[i].name; i++)
        sshcrypto_kexs[i].flagenabled = sshcrypto_kexs[i].cryptotype & sshcrypto_TYPENEWCRYPTO;
    for (int i = 0; sshcrypto_ciphers[i].name; i++)
        sshcrypto_ciphers[i].flagenabled =
            sshcrypto_ciphers[i].cryptotype & sshcrypto_TYPENEWCRYPTO;
}

static int handle_connection(int fd)
{
    packet_init();
    channel_init();
    message.len = scratch.len = 0;
    ssh_transport_set(fd);
    ssh_transport_deadline(SSH_HANDSHAKE_TIMEOUT_MS);
    if (!packet_hello_send() || !packet_hello_receive() || !packet_kex_send() ||
        !packet_kex_receive() || !packet_kexdh(SSH_KEY_DIR, &message, &scratch))
        return -1;
    packet.flagkeys = 1;
    if (!packet_auth(&message, &scratch, 0))
        return -1;
    packet.flagauthorized = 1;
    ssh_transport_deadline(3600000);

    for (;;) {
        if (stop_requested)
            return -1;
        if (channel_writeisready() && !channel_write())
            return -1;
        if (channel_readisready() && packet_putisready())
            packet_channel_send_data(&scratch);
        if (channel_extendedreadisready() && packet_putisready())
            packet_channel_send_extendeddata(&scratch);
        if (channel_iseof() && !packet.flagclosesent) {
            int exit_signal, exit_code;
            if (channel_waitnohang(&exit_signal, &exit_code)) {
                packet_channel_send_eof(&scratch);
                if (!packet_channel_send_close(&scratch, exit_signal, exit_code))
                    return -1;
            }
        }
        if (packet_sendisready() && !packet_send())
            return -1;
        if (packet.flagclosesent && packet.flagchanneleofreceived && !packet_sendisready())
            return 0;
        if (!packet_recvisready() || !packet_recv())
            return -1;

        for (;;) {
            if (!packet_get(&message, 0))
                return -1;
            if (!message.len)
                break;
            switch (message.buf[0]) {
                case SSH_MSG_GLOBAL_REQUEST:
                    if (!packet_global_request(&message))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_OPEN:
                    if (!packet_channel_open(&message, &scratch))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_REQUEST:
                    if (!packet_channel_request(&message, &scratch, 0))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_DATA:
                    if (!packet_channel_recv_data(&message))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_EXTENDED_DATA:
                    if (!packet_channel_recv_extendeddata(&message))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_WINDOW_ADJUST:
                    if (!packet_channel_recv_windowadjust(&message))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_EOF:
                    if (!packet_channel_recv_eof(&message))
                        return -1;
                    break;
                case SSH_MSG_CHANNEL_CLOSE:
                    if (!packet_channel_recv_close(&message))
                        return -1;
                    break;
                case SSH_MSG_KEXINIT:
                    /* Rekey handling is deliberately deferred; close cleanly. */
                    return -1;
                default:
                    if (!packet_unimplemented(&message))
                        return -1;
                    break;
            }
        }
        if (sleep_ms(20) < 0)
            return -1;
    }
}

static int reap_sessions(int sessions[SSH_MAX_SESSIONS])
{
    for (int i = 0; i < SSH_MAX_SESSIONS; i++) {
        if (sessions[i] <= 0)
            continue;
        int status = 0;
        int result = waitpid_nonblock(sessions[i], &status);
        if (result == 0)
            continue;
        sessions[i] = 0;
        /* Exit 112 means an old shell could not be reaped. Stop accepting
         * new sessions until that PTY lifetime has been investigated. */
        if (result < 0 || status == 112)
            return -1;
    }
    return 0;
}

static int stop_sessions(int sessions[SSH_MAX_SESSIONS])
{
    for (int i = 0; i < SSH_MAX_SESSIONS; i++)
        if (sessions[i] > 0)
            (void)kill(sessions[i], SIGTERM);
    int failed = 0;
    for (int n = 0; n < 100; n++) {
        if (reap_sessions(sessions) < 0)
            failed = 1;
        int live = 0;
        for (int i = 0; i < SSH_MAX_SESSIONS; i++)
            live += sessions[i] > 0;
        if (!live)
            return failed ? -1 : 0;
        sleep_ms(20);
    }
    return -1;
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        dprintf(2, "usage: sshd\n");
        return 2;
    }
    channel_init();
    global_init();
    if (signal(SIGTERM, stop_service) == (signal_handler_t)-1)
        return 1;
    if (signal(SIGPIPE, SIG_IGN) == (signal_handler_t)-1)
        return 1;
    log_init(2, "sshd", 0, 0);
    enable_crypto();
    if (load_host_public_key() != 0) {
        dprintf(2, "sshd: missing or invalid persistent Ed25519 host key\n");
        return 1;
    }
    /* netmanager starts before us, but its DHCP child can finish later.
     * Keep the service alive until an address and link are available. */
    int listener = OS_ERR_UNAVAILABLE;
    while (!stop_requested) {
        listener = tcp_listen(22);
        if (listener >= 0 || (listener != OS_ERR_NET_UNREACH && listener != OS_ERR_UNAVAILABLE))
            break;
        if (sleep_ms(250) < 0 && stop_requested)
            break;
    }
    if (stop_requested)
        return 0;
    if (listener < 0) {
        dprintf(2, "sshd: listen failed (%d)\n", listener);
        return 1;
    }
    printf("sshd: listening on TCP 22\n");
    int sessions[SSH_MAX_SESSIONS] = {0};
    int failed = 0;
    while (!stop_requested) {
        if (reap_sessions(sessions) < 0) {
            failed = 1;
            break;
        }
        udp_peer_t peer;
        int fd = tcp_accept(listener, &peer, 1000);
        if (fd == NET_ERR_TIMEOUT || fd == NET_TCP_ERR_ACCEPT_RETRY)
            continue;
        if (fd < 0)
            break;
        if (reap_sessions(sessions) < 0) {
            close(fd);
            failed = 1;
            break;
        }
        int slot = -1;
        for (int i = 0; i < SSH_MAX_SESSIONS; i++)
            if (!sessions[i]) {
                slot = i;
                break;
            }
        if (slot < 0) {
            close(fd);
            continue;
        }
        int child = fork();
        if (child == 0) {
            close(listener);
            int completed = handle_connection(fd) == 0;
            int cleanup_result = ssh_channel_cleanup();
            printf("sshd: connection %s\n", completed ? "completed" : "rejected or interrupted");
            close(fd);
            global_purge();
            exit(cleanup_result < 0 ? 112 : 0);
        }
        close(fd);
        if (child < 0) {
            failed = 1;
            break;
        }
        sessions[slot] = child;
    }
    close(listener);
    if (stop_sessions(sessions) < 0)
        failed = 1;
    global_purge();
    return failed || !stop_requested ? 1 : 0;
}
