#include "const.h"
#include "exec_args.h"
#include "uconst.h"
#include "usyscall_nr.h"
#include <stdint.h>
#include "fs/fs.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "task.h"
#include "machine/usb/scan.h"
#include "uterminal.h"
#include "net/net.h"

uint64_t sys_time(void);
int sys_open(const char *path, int flags, int mode);
ssize_t sys_read(int fd, char *buf, size_t count);
ssize_t sys_write(int fd, const char *buf, size_t count);
int sys_close(int fd);
off_t sys_lseek(int fd, off_t offset, int whence);
int sys_mkdir(const char *path, int mode);
int sys_rmdir(const char *path);
int sys_unlink(const char *path);
int sys_chdir(const char *path);
int sys_ftruncate(int fd, off_t length);
int sys_truncate(const char *path, off_t length);
int sys_rename(const char *oldpath, const char *newpath);
int sys_dup(int oldfd);
int sys_dup2(int oldfd, int newfd);
int sys_getcwd(char *buf, size_t size);
int sys_mount(const char *dev_path,const char *to_path);
int sys_umount(const char *target_path);
int sys_reload_partition(char *target);
int sys_getdent(int fd, struct dirent __user *dirp, unsigned int count);
_Noreturn void sys_exit(int exit_status);
void sys_yield(void);
int sys_waitpid(int pid, int *status);
int sys_waitpid_nonblock(int pid, int *status);
int sys_waitpid_posix(int pid, int *status, int options);
int sys_sync(void);
int sys_execv(const char* path, char* const argv[]);
int sys_reboot(int cmd);
int sys_clock_gettime(void *addr);
int sys_clock_getmonotonic(void *addr);
int sys_clock_settime(const void *addr);
int sys_getrandom(void *user, size_t requested);
int sys_sleep_ms(uint32_t milliseconds);
int sys_pipe(int pipe[2]);
int sys_fstat(int fd, stat_t *stat);
int sys_uuid_config(char *path, char uuid[37], bool read);
int sys_tty_getattr(int fd, termios_t *settings);
int sys_tty_setattr(int fd, const termios_t *settings);
int sys_tty_getsize(int fd, tty_size_t *size);
int sys_pty_getindex(int fd);
int sys_getppid(void);
int sys_tty_getpgrp(int fd);
int sys_tty_setpgrp(int fd, int pgid);

static int user_tty_getattr(int fd, termios_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), true))
        return OS_ERR_BAD_ADDRESS;
    termios_t settings;
    int result = sys_tty_getattr(fd, &settings);
    if (!result) *user = settings;
    return result;
}

static int user_tty_setattr(int fd, const termios_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), false))
        return OS_ERR_BAD_ADDRESS;
    termios_t settings = *user;
    return sys_tty_setattr(fd, &settings);
}

static int user_tty_getsize(int fd, tty_size_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), true))
        return OS_ERR_BAD_ADDRESS;
    tty_size_t size;
    int result = sys_tty_getsize(fd, &size);
    if (!result) *user = size;
    return result;
}

/* Only the syscall table uses these wrappers; kernel callers keep their buffers. */
static char *user_path_snapshot(const char *path, int *error)
{
    uint64_t cr3 = get_current()->cr3;
    *error = OS_ERR_BAD_ADDRESS;
    if (!user_cstring_accessible(cr3, path, USER_PATH_MAX_BYTES)) {
        if (user_buffer_accessible(cr3, path, USER_PATH_MAX_BYTES, false))
            *error = OS_ERR_TOO_LARGE;
        return NULL;
    }
    size_t length = 0;
    while (length < USER_PATH_MAX_BYTES && path[length])
        length++;
    if (length == USER_PATH_MAX_BYTES) {
        *error = OS_ERR_TOO_LARGE;
        return NULL;
    }
    char *snapshot = kmalloc(length + 1);
    if (!snapshot) {
        *error = OS_ERR_NO_MEMORY;
        return NULL;
    }
    memcpy(snapshot, path, length + 1);
    if (snapshot[length] != '\0') {
        kfree(snapshot);
        *error = OS_ERR_AGAIN;
        return NULL;
    }
    return snapshot;
}

static int user_open(const char *path, int flags, int mode)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_open(snapshot, flags, mode);
    kfree(snapshot);
    return ret;
}

static int user_mkdir(const char *path, int mode)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_mkdir(snapshot, mode);
    kfree(snapshot);
    return ret;
}

static int user_rmdir(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_rmdir(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_unlink(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_unlink(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_chdir(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_chdir(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_umount(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_umount(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_usb_unplug(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot) return error;
    int result = sys_usb_unplug(snapshot);
    kfree(snapshot);
    return result;
}

static int user_truncate(const char *path, off_t length)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_truncate(snapshot, length);
    kfree(snapshot);
    return ret;
}

static int user_rename(const char *oldpath, const char *newpath)
{
    int error;
    char *old_snapshot = user_path_snapshot(oldpath, &error);
    if (!old_snapshot)
        return error;
    char *new_snapshot = user_path_snapshot(newpath, &error);
    if (!new_snapshot) {
        kfree(old_snapshot);
        return error;
    }
    int ret = sys_rename(old_snapshot, new_snapshot);
    kfree(new_snapshot);
    kfree(old_snapshot);
    return ret;
}

static int user_mount(const char *dev_path, const char *to_path)
{
    int error;
    char *dev_snapshot = user_path_snapshot(dev_path, &error);
    if (!dev_snapshot)
        return error;
    char *to_snapshot = user_path_snapshot(to_path, &error);
    if (!to_snapshot) {
        kfree(dev_snapshot);
        return error;
    }
    int ret = sys_mount(dev_snapshot, to_snapshot);
    kfree(to_snapshot);
    kfree(dev_snapshot);
    return ret;
}

static int user_reload_partition(char *target)
{
    int error;
    char *snapshot = user_path_snapshot(target, &error);
    if (!snapshot)
        return error;
    int ret = sys_reload_partition(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_uuid_config(char *path, char uuid[37], bool read)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_uuid_config(snapshot, uuid, read);
    kfree(snapshot);
    return ret;
}

static int user_exec_vector_accessible(char *const vector[])
{
    uint64_t cr3 = get_current()->cr3;
    uintptr_t base = (uintptr_t)vector;
    for (size_t i = 0; i <= EXEC_MAX_ARGS; i++) {
        size_t offset = i * sizeof(char *);
        if (base > UINTPTR_MAX - offset)
            return OS_ERR_BAD_ADDRESS;
        char *const *slot = (char *const *)(base + offset);
        if (!user_buffer_accessible(cr3, slot, sizeof(*slot), false))
            return OS_ERR_BAD_ADDRESS;
        char *arg = *slot;
        if (!arg) return 0;
        if (i == EXEC_MAX_ARGS)
            return OS_ERR_TOO_LARGE;
        if (!user_cstring_accessible(cr3, arg, EXEC_ARG_BYTES_LIMIT))
            return OS_ERR_BAD_ADDRESS;
    }
    return OS_ERR_TOO_LARGE;
}

static int user_execv(const char *path, char *const argv[])
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES)) return OS_ERR_BAD_ADDRESS;
    int argument_error = user_exec_vector_accessible(argv);
    if (argument_error < 0) return argument_error;
    return sys_execv(path, argv);
}

static int user_execve(const char *path, char *const argv[],
                       char *const envp[])
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES)) return OS_ERR_BAD_ADDRESS;
    int argument_error = user_exec_vector_accessible(argv);
    if (argument_error < 0) return argument_error;
    if (envp) {
        argument_error = user_exec_vector_accessible(envp);
        if (argument_error < 0) return argument_error;
    }
    return sys_execve(path, argv, envp);
}

void *syscall_table[MAX_SYSCALL_NUM] = {
    [OS_SYS_TIME] = sys_time,
    [OS_SYS_OPEN] = user_open,
    [OS_SYS_READ] = sys_read,
    [OS_SYS_WRITE] = sys_write,
    [OS_SYS_CLOSE] = sys_close,
    [OS_SYS_LSEEK] = sys_lseek,
    [OS_SYS_MKDIR] = user_mkdir,
    [OS_SYS_RMDIR] = user_rmdir,
    [OS_SYS_UNLINK] = user_unlink,
    [OS_SYS_CHDIR] = user_chdir,
    [OS_SYS_FTRUNCATE] = sys_ftruncate,
    [OS_SYS_TRUNCATE] = user_truncate,
    [OS_SYS_RENAME] = user_rename,
    [OS_SYS_DUP] = sys_dup,
    [OS_SYS_DUP2] = sys_dup2,
    [OS_SYS_GETCWD] = sys_getcwd,
    [OS_SYS_MOUNT] = user_mount,
    [OS_SYS_UMOUNT] = user_umount,
    [OS_SYS_RELOAD_PARTITION] = user_reload_partition,
    [OS_SYS_GETDENT] = sys_getdent,
    [OS_SYS_EXIT] = sys_exit,
    [OS_SYS_YIELD] = sys_yield,
    [OS_SYS_WAITPID] = sys_waitpid,
    [OS_SYS_SYNC] = sys_sync,
    [OS_SYS_FORK] = NULL, /* assembly special case */
    [OS_SYS_EXECV] = user_execv,
    [OS_SYS_REBOOT] = sys_reboot,
    [OS_SYS_CLOCK_GETTIME] = sys_clock_gettime,
    [OS_SYS_PIPE] = sys_pipe,
    [OS_SYS_FSTAT] = sys_fstat,
    [OS_SYS_UUID_CONFIG] = user_uuid_config,
    [OS_SYS_USB_SCAN] = sys_usb_scan,
    [OS_SYS_USB_UNPLUG] = user_usb_unplug,
    [OS_SYS_TTY_GETATTR] = user_tty_getattr,
    [OS_SYS_TTY_SETATTR] = user_tty_setattr,
    [OS_SYS_TTY_GETSIZE] = user_tty_getsize,
    [OS_SYS_EXECVE] = user_execve,
    [OS_SYS_NET_PING] = net_ping,
    [OS_SYS_UDP_OPEN] = net_udp_open,
    [OS_SYS_UDP_SENDTO] = net_udp_sendto,
    [OS_SYS_UDP_RECVFROM] = net_udp_recvfrom,
    [OS_SYS_NET_GET_INFO] = net_get_info,
    [OS_SYS_NET_SET_CONFIG] = net_set_config,
    [OS_SYS_NET_PROBE_ADDRESS] = net_probe_address,
    [OS_SYS_SLEEP_MS] = sys_sleep_ms,
    [OS_SYS_TCP_CONNECT] = net_tcp_connect,
    [OS_SYS_TCP_SEND] = net_tcp_send,
    [OS_SYS_TCP_RECV] = net_tcp_recv,
    [OS_SYS_TCP_CLOSE] = net_tcp_close,
    [OS_SYS_WAITPID_NONBLOCK] = sys_waitpid_nonblock,
    [OS_SYS_TERMINATE_CHILD] = sys_terminate_child,
    [OS_SYS_TCP_LISTEN] = net_tcp_listen,
    [OS_SYS_TCP_ACCEPT] = net_tcp_accept,
    [OS_SYS_NET_GET_ERROR] = net_get_error,
    [OS_SYS_TCP_SET_FAILURE_TIMEOUT] = net_tcp_set_failure_timeout,
    [OS_SYS_TCP_GET_STATUS] = net_tcp_get_status,
    [OS_SYS_TCP_SHUTDOWN_WRITE] = net_tcp_shutdown_write,
    [OS_SYS_TCP_SET_NODELAY] = net_tcp_set_nodelay,
    [OS_SYS_TCP_SEND_URGENT] = net_tcp_send_urgent,
    [OS_SYS_UDP_OPEN_EX] = net_udp_open_ex,
    [OS_SYS_UDP_PATH_MTU] = net_udp_path_mtu,
    [OS_SYS_SIGNAL_ACTION] = sys_signal_action,
    [OS_SYS_KILL] = sys_kill,
    [OS_SYS_SIGRETURN] = NULL, /* assembly special case */
    [OS_SYS_GETPID] = sys_getpid,
    [OS_SYS_GETPGRP] = sys_getpgrp,
    [OS_SYS_SETPGID] = sys_setpgid,
    [OS_SYS_TTY_GETPGRP] = sys_tty_getpgrp,
    [OS_SYS_TTY_SETPGRP] = sys_tty_setpgrp,
    [OS_SYS_CLOCK_GETMONOTONIC] = sys_clock_getmonotonic,
    [OS_SYS_CLOCK_SETTIME] = sys_clock_settime,
    [OS_SYS_GETRANDOM] = sys_getrandom,
    [OS_SYS_PTY_GETINDEX] = sys_pty_getindex,
    [OS_SYS_GETPPID] = sys_getppid,
    [OS_SYS_WAITPID_POSIX] = sys_waitpid_posix,
};
