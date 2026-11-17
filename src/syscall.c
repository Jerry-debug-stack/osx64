#include "const.h"
#include "exec_args.h"
#include "uconst.h"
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
        return -1;
    termios_t settings;
    int result = sys_tty_getattr(fd, &settings);
    if (!result) *user = settings;
    return result;
}

static int user_tty_setattr(int fd, const termios_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), false))
        return -1;
    termios_t settings = *user;
    return sys_tty_setattr(fd, &settings);
}

static int user_tty_getsize(int fd, tty_size_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), true))
        return -1;
    tty_size_t size;
    int result = sys_tty_getsize(fd, &size);
    if (!result) *user = size;
    return result;
}

/* Only the syscall table uses these wrappers; kernel callers keep their buffers. */
static char *user_path_snapshot(const char *path)
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES))
        return NULL;
    size_t length = 0;
    while (length < USER_PATH_MAX_BYTES && path[length])
        length++;
    if (length == USER_PATH_MAX_BYTES)
        return NULL;
    char *snapshot = kmalloc(length + 1);
    if (!snapshot)
        return NULL;
    memcpy(snapshot, path, length + 1);
    if (snapshot[length] != '\0') {
        kfree(snapshot);
        return NULL;
    }
    return snapshot;
}

static int user_open(const char *path, int flags, int mode)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_open(snapshot, flags, mode);
    kfree(snapshot);
    return ret;
}

static int user_mkdir(const char *path, int mode)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_mkdir(snapshot, mode);
    kfree(snapshot);
    return ret;
}

static int user_rmdir(const char *path)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_rmdir(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_unlink(const char *path)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_unlink(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_chdir(const char *path)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_chdir(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_umount(const char *path)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_umount(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_usb_unplug(const char *path)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot) return -1;
    int result = sys_usb_unplug(snapshot);
    kfree(snapshot);
    return result;
}

static int user_truncate(const char *path, off_t length)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
    int ret = sys_truncate(snapshot, length);
    kfree(snapshot);
    return ret;
}

static int user_rename(const char *oldpath, const char *newpath)
{
    char *old_snapshot = user_path_snapshot(oldpath);
    if (!old_snapshot)
        return -1;
    char *new_snapshot = user_path_snapshot(newpath);
    if (!new_snapshot) {
        kfree(old_snapshot);
        return -1;
    }
    int ret = sys_rename(old_snapshot, new_snapshot);
    kfree(new_snapshot);
    kfree(old_snapshot);
    return ret;
}

static int user_mount(const char *dev_path, const char *to_path)
{
    char *dev_snapshot = user_path_snapshot(dev_path);
    if (!dev_snapshot)
        return -1;
    char *to_snapshot = user_path_snapshot(to_path);
    if (!to_snapshot) {
        kfree(dev_snapshot);
        return -1;
    }
    int ret = sys_mount(dev_snapshot, to_snapshot);
    kfree(to_snapshot);
    kfree(dev_snapshot);
    return ret;
}

static int user_reload_partition(char *target)
{
    char *snapshot = user_path_snapshot(target);
    if (!snapshot)
        return -1;
    int ret = sys_reload_partition(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_uuid_config(char *path, char uuid[37], bool read)
{
    char *snapshot = user_path_snapshot(path);
    if (!snapshot)
        return -1;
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
            return EXEC_ERR_ARGS;
        char *const *slot = (char *const *)(base + offset);
        if (!user_buffer_accessible(cr3, slot, sizeof(*slot), false))
            return EXEC_ERR_ARGS;
        char *arg = *slot;
        if (!arg) return 0;
        if (i == EXEC_MAX_ARGS ||
            !user_cstring_accessible(cr3, arg, EXEC_ARG_BYTES_LIMIT))
            return EXEC_ERR_ARGS;
    }
    return EXEC_ERR_ARGS;
}

static int user_execv(const char *path, char *const argv[])
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES)) return EXEC_ERR_INVALID;
    if (user_exec_vector_accessible(argv) != 0) return EXEC_ERR_ARGS;
    return sys_execv(path, argv);
}

static int user_execve(const char *path, char *const argv[],
                       char *const envp[])
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES)) return EXEC_ERR_INVALID;
    if (user_exec_vector_accessible(argv) != 0 ||
        user_exec_vector_accessible(envp) != 0) return EXEC_ERR_ARGS;
    return sys_execve(path, argv, envp);
}

void *syscall_table[MAX_SYSCALL_NUM] = {
    sys_time,
    user_open,
    sys_read,
    sys_write,
    sys_close,
    sys_lseek,
    user_mkdir,
    user_rmdir,
    user_unlink,
    user_chdir,
    sys_ftruncate,
    user_truncate,
    user_rename,
    sys_dup,
    sys_dup2,
    sys_getcwd,
    user_mount,
    user_umount,
    user_reload_partition,
    sys_getdent,
    sys_exit,
    sys_yield,
    sys_waitpid,
    sys_sync,
    NULL, /* fork */
    user_execv,
    sys_reboot,
    sys_clock_gettime,
    sys_pipe,
    sys_fstat,
    user_uuid_config,
    sys_usb_scan,
    user_usb_unplug,
    user_tty_getattr,
    user_tty_setattr,
    user_tty_getsize,
    user_execve,
    net_ping,
    net_udp_open,
    net_udp_sendto,
    net_udp_recvfrom,
    net_get_info,
    net_set_config,
    net_probe_address,
    sys_sleep_ms,
    net_tcp_connect,
    net_tcp_send,
    net_tcp_recv,
    net_tcp_close,
    sys_waitpid_nonblock,
    sys_terminate_child,
    net_tcp_listen,
    net_tcp_accept,
    net_get_error,
    net_tcp_set_failure_timeout,
    net_tcp_get_status,
    net_tcp_shutdown_write,
    net_tcp_set_nodelay,
    net_tcp_send_urgent,
    net_udp_open_ex,
    net_udp_path_mtu,
    sys_signal_action,
    sys_kill,
    NULL, /* sigreturn: assembly needs the saved user register frame */
    sys_getpid,
    sys_getpgrp,
    sys_setpgid,
    sys_tty_getpgrp,
    sys_tty_setpgrp,
    sys_clock_getmonotonic,
    sys_clock_settime,
    sys_getrandom,
    sys_pty_getindex,
    sys_getppid,
};
