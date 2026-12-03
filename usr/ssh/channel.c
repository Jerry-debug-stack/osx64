/* One-account TinySSH session channel: a PTY for interactive shells, pipes
 * for commands that must preserve stdout, stderr, and stdin separately. */
#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "uenv.h"
#include "usignal.h"
#include "vendor/tinyssh/channel.h"
#include "vendor/tinyssh/global.h"
#include "vendor/tinyssh/purge.h"

#define SSH_MASTER "/dev/ptmx"
#define SSH_DEFAULT_SHELL "/bin/osh"
#define SSH_COMMAND_SHELL "/bin/sh"
#define SSH_FD_LIMIT 64

struct channel channel;
static int child_done;
static int child_status;

static void close_fd(int *fd)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
}

static int make_nonblocking(int fd)
{
    int flags = os_fcntl(fd, F_GETFL, 0);
    return flags >= 0 && os_fcntl(fd, F_SETFL, (uintptr_t)(flags | O_NONBLOCK)) == 0;
}

static void close_pipe_ends(int parent[3], int child[3])
{
    for (int i = 0; i < 3; i++) {
        close_fd(&parent[i]);
        close_fd(&child[i]);
    }
}

static int open_command_pipes(int parent[3], int child[3])
{
    for (int i = 0; i < 3; i++) {
        int pair[2];
        if (pipe(pair) < 0)
            return 0;
        /* stdin flows to the child; stdout and stderr flow from it. */
        parent[i] = pair[i == 0 ? 1 : 0];
        child[i] = pair[i == 0 ? 0 : 1];
        if (!make_nonblocking(parent[i]))
            return 0;
    }
    return 1;
}

static void check_child(void)
{
    if (channel.pid <= 0 || child_done)
        return;
    int status = 0;
    int result = waitpid_nonblock((int)channel.pid, &status);
    if (result > 0 || result < 0) {
        child_done = 1;
        child_status = result > 0 ? status : 1;
    }
}

void channel_init(void)
{
    purge(&channel, sizeof channel);
    channel.fd0 = channel.fd1 = channel.fd2 = -1;
    channel.master = channel.slave = -1;
    child_done = child_status = 0;
}

void channel_purge(void)
{
    purge(&channel, sizeof channel);
    child_done = child_status = 0;
}

int channel_open(const char *user, crypto_uint32 id, crypto_uint32 remote_window,
                 crypto_uint32 maxpacket, crypto_uint32 *local_window)
{
    if (!user || strcmp(user, "root") || !local_window || !maxpacket || channel.maxpacket ||
        channel.pid)
        return 0;
    channel.id = id;
    channel.maxpacket = maxpacket;
    channel.remotewindow = remote_window;
    channel.localwindow = CHANNEL_BUFSIZE;
    *local_window = channel.localwindow;
    strcpy(channel.user, "root");
    return 1;
}

int channel_openterminal(const char *term, crypto_uint32 columns, crypto_uint32 rows,
                         crypto_uint32 pixels_x, crypto_uint32 pixels_y)
{
    (void)term;
    if (!channel.maxpacket || channel.pid || channel.flagterminal)
        return 0;
    int master = open(SSH_MASTER, O_RDWR | O_NOCTTY, 0);
    if (master < 0)
        return 0;
    int index = pty_getindex(master);
    char slave_path[32];
    if (index < 0 ||
        u_format(slave_path, sizeof(slave_path), "/dev/pty_s%d", index) >= sizeof(slave_path)) {
        close(master);
        return 0;
    }
    int slave = open(slave_path, O_RDWR | O_NOCTTY, 0);
    if (slave < 0) {
        close(master);
        return 0;
    }
    channel.master = master;
    channel.slave = slave;
    channel.flagterminal = 1;
    channel.a = columns;
    channel.b = rows;
    channel.x = pixels_x;
    channel.y = pixels_y;
    tty_size_t size = {
        .rows = (uint16_t)(rows ? rows : 25),
        .columns = (uint16_t)(columns ? columns : 80),
    };
    (void)tty_setsize(channel.master, &size);
    return 1;
}

void channel_ptyresize(crypto_uint32 columns, crypto_uint32 rows, crypto_uint32 pixels_x,
                       crypto_uint32 pixels_y)
{
    channel.a = columns;
    channel.b = rows;
    channel.x = pixels_x;
    channel.y = pixels_y;
    if (channel.master >= 0) {
        tty_size_t size = {
            .rows = (uint16_t)(rows ? rows : 25),
            .columns = (uint16_t)(columns ? columns : 80),
        };
        (void)tty_setsize(channel.master, &size);
    }
}

int channel_env(const char *name, const char *value)
{
    (void)name;
    (void)value;
    return 0;
}

int channel_exec(const char *command)
{
    if (!channel.maxpacket || channel.pid || (!channel.flagterminal && !command) ||
        (channel.flagterminal && channel.slave < 0))
        return 0;
    int parent[3] = {-1, -1, -1};
    int child[3] = {-1, -1, -1};
    if (!channel.flagterminal && !open_command_pipes(parent, child)) {
        close_pipe_ends(parent, child);
        return 0;
    }
    int pid = fork();
    if (pid < 0) {
        close_pipe_ends(parent, child);
        return 0;
    }
    if (pid == 0) {
        if (channel.flagterminal) {
            close(channel.master);
            if (dup2(channel.slave, 0) != 0 || dup2(channel.slave, 1) != 1 ||
                dup2(channel.slave, 2) != 2)
                exit(111);
            if (channel.slave > 2)
                close(channel.slave);
        } else {
            for (int i = 0; i < 3; i++)
                close(parent[i]);
            for (int i = 0; i < 3; i++)
                if (dup2(child[i], i) != i)
                    exit(111);
            for (int i = 0; i < 3; i++)
                if (child[i] > 2)
                    close(child[i]);
        }
        for (int fd = 3; fd < SSH_FD_LIMIT; fd++)
            close(fd);
        /* The server ignores SIGPIPE while writing to child stdin. The shell
         * and its descendants should retain the ordinary pipe behavior. */
        signal(SIGPIPE, SIG_DFL);
        chdir("/root");
        char path[128];
        const char *root = getenv("OS_ROOT");
        const char *shell = command ? SSH_COMMAND_SHELL : SSH_DEFAULT_SHELL;
        if (root && root[0] == '/' &&
            u_format(path, sizeof(path), "%s/bin/%s", root, command ? "sh" : "osh") < sizeof(path))
            shell = path;
        char *argv[] = {(char *)shell, command ? "-c" : NULL, (char *)command, NULL};
        execv(shell, argv);
        exit(111);
    }
    channel.pid = pid;
    if (channel.flagterminal) {
        close_fd(&channel.slave);
        channel.fd0 = channel.fd1 = channel.master;
        channel.fd2 = -1;
    } else {
        for (int i = 0; i < 3; i++)
            close_fd(&child[i]);
        channel.fd0 = parent[0];
        channel.fd1 = parent[1];
        channel.fd2 = parent[2];
    }
    if (channel.remoteeof)
        channel_puteof();
    return 1;
}

void channel_put(unsigned char *data, long long length)
{
    if (!channel.maxpacket || length < 0 || (crypto_uint32)length > channel.localwindow ||
        (length && !data))
        global_die(111);
    channel.localwindow -= (crypto_uint32)length;
    if (channel.pid <= 0 || channel.fd0 < 0 || channel.remoteeof)
        return;
    if (channel.len0 + length > CHANNEL_BUFSIZE)
        global_die(111);
    memcpy(channel.buf0 + channel.len0, data, (size_t)length);
    channel.len0 += length;
}

void channel_putextended(long long length)
{
    if (length < 0 || (crypto_uint32)length > channel.localwindow)
        global_die(111);
    channel.localwindow -= (crypto_uint32)length;
}

void channel_puteof(void)
{
    channel.remoteeof = 1;
    if (!channel.flagterminal && channel.pid > 0 && channel.len0 == 0)
        close_fd(&channel.fd0);
}

void channel_close(void)
{
    channel.flagclosed = 1;
    channel_puteof();
}

int channel_putisready(void)
{
    return channel.maxpacket && channel.pid > 0 && channel.fd0 >= 0 && !channel.remoteeof &&
           channel.len0 < CHANNEL_BUFSIZE;
}

long long channel_read(unsigned char *buffer, long long length)
{
    if (!buffer || length <= 0 || channel.fd1 < 0 || !channel.remotewindow)
        return 0;
    if ((crypto_uint32)length > channel.remotewindow)
        length = channel.remotewindow;
    if (length > 4096)
        length = 4096;
    ssize_t n = read(channel.fd1, (char *)buffer, (size_t)length);
    if (n > 0) {
        channel.remotewindow -= (crypto_uint32)n;
        return n;
    }
    if (!channel.flagterminal && n != OS_ERR_AGAIN && n != OS_ERR_INTERRUPTED) {
        close_fd(&channel.fd1);
    } else {
        check_child();
        if (child_done && channel.fd1 >= 0 && n != OS_ERR_AGAIN) {
            close_fd(&channel.fd1);
            channel.fd0 = channel.master = -1;
        }
    }
    return 0;
}

long long channel_extendedread(unsigned char *buffer, long long length)
{
    if (!buffer || length <= 0 || channel.fd2 < 0 || !channel.remotewindow)
        return 0;
    if ((crypto_uint32)length > channel.remotewindow)
        length = channel.remotewindow;
    if (length > 4096)
        length = 4096;
    ssize_t n = read(channel.fd2, (char *)buffer, (size_t)length);
    if (n > 0) {
        channel.remotewindow -= (crypto_uint32)n;
        return n;
    }
    if (n != OS_ERR_AGAIN && n != OS_ERR_INTERRUPTED)
        close_fd(&channel.fd2);
    return 0;
}

static int fd_readable(int fd)
{
    os_pollfd_t event = {.fd = fd, .events = OS_POLLIN};
    return os_poll(&event, 1, 0) > 0 && (event.revents & (OS_POLLIN | OS_POLLHUP | OS_POLLERR));
}

static int fd_writable(int fd)
{
    os_pollfd_t event = {.fd = fd, .events = OS_POLLOUT};
    return os_poll(&event, 1, 0) > 0 && (event.revents & (OS_POLLOUT | OS_POLLHUP | OS_POLLERR));
}

int channel_readisready(void)
{
    return channel.maxpacket && channel.pid > 0 && channel.fd1 >= 0 && channel.remotewindow > 0 &&
           (channel.flagterminal || fd_readable(channel.fd1));
}

int channel_extendedreadisready(void)
{
    return channel.maxpacket && channel.pid > 0 && channel.fd2 >= 0 && channel.remotewindow > 0 &&
           fd_readable(channel.fd2);
}

void channel_writehangup(void)
{
    if (!channel.flagterminal)
        close_fd(&channel.fd0);
    channel.fd0 = -1;
    channel.len0 = 0;
}

int channel_write(void)
{
    if (channel.fd0 < 0)
        return 0;
    if (!channel.len0)
        return 1;
    ssize_t n = write(channel.fd0, (const char *)channel.buf0, (size_t)channel.len0);
    if (n == OS_ERR_AGAIN || n == OS_ERR_INTERRUPTED || n == 0)
        return 1;
    if (n < 0) {
        channel_writehangup();
        /* A command may exit before the client finishes sending stdin.
         * Its stdout, stderr, and exit status still belong to this session. */
        return !channel.flagterminal;
    }
    memmove(channel.buf0, channel.buf0 + n, (size_t)(channel.len0 - n));
    channel.len0 -= n;
    if (!channel.len0 && channel.remoteeof && !channel.flagterminal)
        close_fd(&channel.fd0);
    return 1;
}

int channel_writeisready(void)
{
    return channel.maxpacket && channel.pid > 0 && channel.fd0 >= 0 && channel.len0 > 0 &&
           (channel.flagterminal || fd_writable(channel.fd0));
}

int channel_iseof(void)
{
    check_child();
    return channel.maxpacket && child_done && channel.fd1 < 0 && channel.fd2 < 0;
}

int channel_waitnohang(int *signal, int *code)
{
    if (!signal || !code)
        return 0;
    check_child();
    if (!child_done)
        return 0;
    *signal = 0;
    *code = child_status;
    channel.pid = -1;
    return 1;
}

int channel_getfd0(void)
{
    return channel.fd0;
}
int channel_getfd1(void)
{
    return channel.fd1;
}
int channel_getfd2(void)
{
    return channel.fd2;
}
long long channel_getlen0(void)
{
    return channel.len0;
}
crypto_uint32 channel_getid(void)
{
    return channel.id;
}
crypto_uint32 channel_getlocalwindow(void)
{
    return channel.localwindow;
}

void channel_incrementremotewindow(crypto_uint32 amount)
{
    if (amount > UINT32_MAX - channel.remotewindow)
        global_die(111);
    channel.remotewindow += amount;
}

void channel_incrementlocalwindow(crypto_uint32 amount)
{
    if (amount > UINT32_MAX - channel.localwindow)
        global_die(111);
    channel.localwindow += amount;
}

int ssh_channel_cleanup(void)
{
    if (channel.fd0 >= 0 && channel.fd0 != channel.master)
        close_fd(&channel.fd0);
    if (channel.fd1 >= 0 && channel.fd1 != channel.master)
        close_fd(&channel.fd1);
    close_fd(&channel.fd2);
    if (channel.master >= 0)
        close(channel.master);
    if (channel.slave >= 0)
        close(channel.slave);
    channel.master = channel.slave = channel.fd0 = channel.fd1 = -1;
    if (channel.pid > 0 && !child_done) {
        terminate_child((int)channel.pid);
        for (int n = 0; n < 50; n++) {
            check_child();
            if (child_done)
                break;
            sleep_ms(20);
        }
        /* Never free this PTY slot while an old shell can still run. */
        if (!child_done)
            return -1;
    }
    channel_init();
    return 0;
}
