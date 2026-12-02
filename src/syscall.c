#include "const.h"
#include "exec_args.h"
#include "uconst.h"
#include "usyscall_nr.h"
#include <stdint.h>
#include "fs/fs.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "task.h"
#include "machine/usb/scan.h"
#include "uterminal.h"
#include "net/net.h"
#include "upoll.h"

uint64_t sys_time(void);
int sys_open(const char *path, int flags, int mode);
int sys_openat(int dirfd, const char *path, int flags, int mode);
int sys_fstatat(int dirfd, const char *path, stat_t *stat, int flags);
int sys_fchmod(int fd, int mode);
int sys_utimensat(int dirfd, const char *path, const k_timespec_t *times,
                  int flags);
int sys_futimens(int fd, const k_timespec_t *times);
int sys_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns,
                     uint64_t *child_user_ns, uint64_t *child_sys_ns);
int sys_mknodat(int dirfd, const char *path, int mode, uint32_t rdev);
int sys_fchmodat(int dirfd, const char *path, int mode, int flags);
int sys_setsid(void);
int sys_getsid(int pid);
int sys_chroot(const char *path);
int sys_unlinkat(int dirfd, const char *path, int flags);
int sys_mkdirat(int dirfd, const char *path, int mode);
int sys_rmdirat(int dirfd, const char *path);
int sys_renameat(int olddirfd, const char *oldpath,
                 int newdirfd, const char *newpath);
int sys_faccessat(int dirfd, const char *path, int mode, int flags);
int sys_linkat(int olddirfd, const char *oldpath,
               int newdirfd, const char *newpath, int flags);
int sys_symlinkat(const char *target, int newdirfd, const char *linkpath);
int sys_readlinkat(int dirfd, const char *path, char *buf, size_t size);
ssize_t sys_read(int fd, char *buf, size_t count);
ssize_t sys_write(int fd, const char *buf, size_t count);
int sys_close(int fd);
off_t sys_lseek(int fd, off_t offset, int whence);
int sys_mkdir(const char *path, int mode);
int sys_rmdir(const char *path);
int sys_unlink(const char *path);
int sys_link(const char *old_path, const char *new_path);
int sys_symlink(const char *target, const char *link_path);
int sys_readlink(const char *path, char *buf, size_t size);
int sys_lstat(const char *path, stat_t *stat);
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
int sys_getdents(int fd, void __user *dirp, size_t count);
_Noreturn void sys_exit(int exit_status);
void sys_yield(void);
int sys_waitpid(int pid, int *status);
int sys_waitpid_nonblock(int pid, int *status);
int sys_waitpid_posix(int pid, int *status, int options);
int sys_sync(void);
int sys_fsync(int fd);
int sys_execv(const char* path, char* const argv[]);
int sys_reboot(int cmd);
int sys_clock_gettime(void *addr);
int sys_clock_getmonotonic(void *addr);
int sys_clock_settime(const void *addr);
int sys_getrandom(void *user, size_t requested);
int sys_sleep_ms(uint32_t milliseconds);
int sys_sleep_ns(uint64_t nanoseconds);
int sys_timer_test(uint64_t nanoseconds, uint32_t signal);
int sys_timer_lazy_test(uint64_t nanoseconds);
int sys_timer_create(int clockid, int notify, int signo, uint64_t *timerid);
int sys_timer_settime(uint64_t timerid, int flags,
                      const os_itimerspec_t *new_value,
                      os_itimerspec_t *old_value);
int sys_timer_gettime(uint64_t timerid, os_itimerspec_t *value);
int sys_timer_delete(uint64_t timerid);
int sys_timer_getoverrun(uint64_t timerid);
int sys_setitimer(int which, const os_itimerval_t *new_value,
                  os_itimerval_t *old_value);
int sys_getitimer(int which, os_itimerval_t *value);
int sys_wait_test(uint64_t nanoseconds);
int sys_wait_test_wake(void);
int sys_pipe(int pipe[2]);
int sys_poll(os_pollfd_t *fds, uint32_t count, int timeout_ms);
int sys_fstat(int fd, stat_t *stat);
int sys_brk(uint64_t new_break);
int sys_fcntl(int fd, int command, uintptr_t argument);
int sys_flock(int fd, int operation);
int sys_sigprocmask(int how, uint32_t set, uint32_t *oldset);
int sys_uuid_config(char *path, char uuid[37], bool read);
int sys_tty_getattr(int fd, termios_t *settings);
int sys_tty_setattr(int fd, const termios_t *settings);
int sys_tty_getsize(int fd, tty_size_t *size);
int sys_tty_setsize(int fd, const tty_size_t *size);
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
    if (!result) result = copy_to_user(user, &settings, sizeof(settings));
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
    if (!result) result = copy_to_user(user, &size, sizeof(size));
    return result;
}

static int user_tty_setsize(int fd, const tty_size_t *user)
{
    if (!user_buffer_accessible(get_current()->cr3, user, sizeof(*user), false))
        return OS_ERR_BAD_ADDRESS;
    tty_size_t size = *user;
    return sys_tty_setsize(fd, &size);
}

/* Only the syscall table uses these wrappers; kernel callers keep their buffers. */
static char *user_path_snapshot(const char *path, int *error)
{
    uint64_t cr3 = get_current()->cr3;
    *error = OS_ERR_BAD_ADDRESS;
    if (!user_cstring_accessible(cr3, path, USER_PATH_MAX_BYTES)) {
        if (user_buffer_accessible(cr3, path, USER_PATH_MAX_BYTES, false))
            *error = OS_ERR_NAME_TOO_LONG;
        return NULL;
    }
    size_t length = 0;
    while (length < USER_PATH_MAX_BYTES && path[length])
        length++;
    if (length == USER_PATH_MAX_BYTES) {
        *error = OS_ERR_NAME_TOO_LONG;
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

static int user_openat(int dirfd, const char *path, int flags, int mode)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_openat(dirfd, snapshot, flags, mode);
    kfree(snapshot);
    return ret;
}

static int user_fstatat(int dirfd, const char *path, stat_t *stat, int flags)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    if (!user_buffer_accessible(get_current()->cr3, stat, sizeof(*stat), true)) {
        kfree(snapshot);
        return OS_ERR_BAD_ADDRESS;
    }
    int ret = sys_fstatat(dirfd, snapshot, stat, flags);
    kfree(snapshot);
    return ret;
}

static int user_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns,
                             uint64_t *child_user_ns, uint64_t *child_sys_ns)
{
    if (!user_buffer_accessible(get_current()->cr3, self_user_ns,
                                sizeof(*self_user_ns), true) ||
        !user_buffer_accessible(get_current()->cr3, self_sys_ns,
                                sizeof(*self_sys_ns), true) ||
        !user_buffer_accessible(get_current()->cr3, child_user_ns,
                                sizeof(*child_user_ns), true) ||
        !user_buffer_accessible(get_current()->cr3, child_sys_ns,
                                sizeof(*child_sys_ns), true))
        return OS_ERR_BAD_ADDRESS;
    uint64_t self_user, self_sys, child_user, child_sys;
    int ret = sys_get_cpu_time(&self_user, &self_sys, &child_user, &child_sys);
    if (ret < 0)
        return ret;
    if (copy_to_user(self_user_ns, &self_user, sizeof(self_user)) < 0 ||
        copy_to_user(self_sys_ns, &self_sys, sizeof(self_sys)) < 0 ||
        copy_to_user(child_user_ns, &child_user, sizeof(child_user)) < 0 ||
        copy_to_user(child_sys_ns, &child_sys, sizeof(child_sys)) < 0)
        return OS_ERR_BAD_ADDRESS;
    return 0;
}

static int user_utimensat(int dirfd, const char *path,
                          const k_timespec_t times[2], int flags)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    k_timespec_t kernel_times[2];
    if (times) {
        if (!user_buffer_accessible(get_current()->cr3, times,
                                    sizeof(*times) * 2, false)) {
            kfree(snapshot);
            return OS_ERR_BAD_ADDRESS;
        }
        kernel_times[0].sec = times[0].sec;
        kernel_times[0].nsec = times[0].nsec;
        kernel_times[1].sec = times[1].sec;
        kernel_times[1].nsec = times[1].nsec;
    }
    int ret = sys_utimensat(dirfd, snapshot, times ? kernel_times : NULL,
                            flags);
    kfree(snapshot);
    return ret;
}

static int user_futimens(int fd, const k_timespec_t times[2])
{
    k_timespec_t kernel_times[2];
    if (times) {
        if (!user_buffer_accessible(get_current()->cr3, times,
                                    sizeof(*times) * 2, false))
            return OS_ERR_BAD_ADDRESS;
        kernel_times[0].sec = times[0].sec;
        kernel_times[0].nsec = times[0].nsec;
        kernel_times[1].sec = times[1].sec;
        kernel_times[1].nsec = times[1].nsec;
    }
    return sys_futimens(fd, times ? kernel_times : NULL);
}

static int user_fchmodat(int dirfd, const char *path, int mode, int flags)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_fchmodat(dirfd, snapshot, mode, flags);
    kfree(snapshot);
    return ret;
}

static int user_chroot(const char *path)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_chroot(snapshot);
    kfree(snapshot);
    return ret;
}

static int user_mknodat(int dirfd, const char *path, int mode, uint32_t rdev)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_mknodat(dirfd, snapshot, mode, rdev);
    kfree(snapshot);
    return ret;
}

static int user_fchmod(int fd, int mode)
{
    return sys_fchmod(fd, mode);
}

static int user_unlinkat(int dirfd, const char *path, int flags)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_unlinkat(dirfd, snapshot, flags);
    kfree(snapshot);
    return ret;
}

static int user_mkdirat(int dirfd, const char *path, int mode)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_mkdirat(dirfd, snapshot, mode);
    kfree(snapshot);
    return ret;
}

static int user_renameat(int olddirfd, const char *oldpath,
                         int newdirfd, const char *newpath)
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
    int ret = sys_renameat(olddirfd, old_snapshot, newdirfd, new_snapshot);
    kfree(new_snapshot);
    kfree(old_snapshot);
    return ret;
}

static int user_faccessat(int dirfd, const char *path, int mode, int flags)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    int ret = sys_faccessat(dirfd, snapshot, mode, flags);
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

static int user_link(const char *old_path, const char *new_path)
{
    int old_error, new_error;
    char *old_snapshot = user_path_snapshot(old_path, &old_error);
    if (!old_snapshot)
        return old_error;
    char *new_snapshot = user_path_snapshot(new_path, &new_error);
    if (!new_snapshot) {
        kfree(old_snapshot);
        return new_error;
    }
    int ret = sys_link(old_snapshot, new_snapshot);
    kfree(old_snapshot);
    kfree(new_snapshot);
    return ret;
}

static int user_symlink(const char *target, const char *link_path)
{
    int target_error, link_error;
    char *target_snapshot = user_path_snapshot(target, &target_error);
    if (!target_snapshot)
        return target_error;
    char *link_snapshot = user_path_snapshot(link_path, &link_error);
    if (!link_snapshot) {
        kfree(target_snapshot);
        return link_error;
    }
    int ret = sys_symlink(target_snapshot, link_snapshot);
    kfree(target_snapshot);
    kfree(link_snapshot);
    return ret;
}

static int user_readlink(const char *path, char *buf, size_t size)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    if (size && !user_buffer_accessible(get_current()->cr3, buf, size, true)) {
        kfree(snapshot);
        return OS_ERR_BAD_ADDRESS;
    }
    int ret = sys_readlink(snapshot, buf, size);
    kfree(snapshot);
    return ret;
}

static int user_lstat(const char *path, stat_t *stat)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    if (!user_buffer_accessible(get_current()->cr3, stat, sizeof(*stat), true)) {
        kfree(snapshot);
        return OS_ERR_BAD_ADDRESS;
    }
    int ret = sys_lstat(snapshot, stat);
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

static int user_linkat(int olddirfd, const char *oldpath,
                       int newdirfd, const char *newpath, int flags)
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
    int ret = sys_linkat(olddirfd, old_snapshot, newdirfd, new_snapshot, flags);
    kfree(new_snapshot);
    kfree(old_snapshot);
    return ret;
}

static int user_symlinkat(const char *target, int newdirfd,
                          const char *linkpath)
{
    int target_error, link_error;
    char *target_snapshot = user_path_snapshot(target, &target_error);
    if (!target_snapshot)
        return target_error;
    char *link_snapshot = user_path_snapshot(linkpath, &link_error);
    if (!link_snapshot) {
        kfree(target_snapshot);
        return link_error;
    }
    int ret = sys_symlinkat(target_snapshot, newdirfd, link_snapshot);
    kfree(target_snapshot);
    kfree(link_snapshot);
    return ret;
}

static int user_readlinkat(int dirfd, const char *path, char *buf, size_t size)
{
    int error;
    char *snapshot = user_path_snapshot(path, &error);
    if (!snapshot)
        return error;
    if (size && !user_buffer_accessible(get_current()->cr3, buf, size, true)) {
        kfree(snapshot);
        return OS_ERR_BAD_ADDRESS;
    }
    int ret = sys_readlinkat(dirfd, snapshot, buf, size);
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
                                 USER_PATH_MAX_BYTES))
        return user_buffer_accessible(get_current()->cr3, path,
                USER_PATH_MAX_BYTES, false) ? OS_ERR_NAME_TOO_LONG :
                OS_ERR_BAD_ADDRESS;
    int argument_error = user_exec_vector_accessible(argv);
    if (argument_error < 0) return argument_error;
    return sys_execv(path, argv);
}

static int user_execve(const char *path, char *const argv[],
                       char *const envp[])
{
    if (!user_cstring_accessible(get_current()->cr3, path,
                                 USER_PATH_MAX_BYTES))
        return user_buffer_accessible(get_current()->cr3, path,
                USER_PATH_MAX_BYTES, false) ? OS_ERR_NAME_TOO_LONG :
                OS_ERR_BAD_ADDRESS;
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
    [OS_SYS_LINK] = user_link,
    [OS_SYS_SYMLINK] = user_symlink,
    [OS_SYS_READLINK] = user_readlink,
    [OS_SYS_LSTAT] = user_lstat,
    [OS_SYS_OPENAT] = user_openat,
    [OS_SYS_FSTATAT] = user_fstatat,
    [OS_SYS_UNLINKAT] = user_unlinkat,
    [OS_SYS_MKDIRAT] = user_mkdirat,
    [OS_SYS_RENAMEAT] = user_renameat,
    [OS_SYS_FACCESSAT] = user_faccessat,
    [OS_SYS_FCHMOD] = user_fchmod,
    [OS_SYS_UTIMENSAT] = user_utimensat,
    [OS_SYS_FUTIMENS] = user_futimens,
    [OS_SYS_GET_CPU_TIME] = user_get_cpu_time,
    [OS_SYS_MKNODAT] = user_mknodat,
    [OS_SYS_FCHMODAT] = user_fchmodat,
    [OS_SYS_SETSID] = sys_setsid,
    [OS_SYS_GETSID] = sys_getsid,
    [OS_SYS_CHROOT] = user_chroot,
    [OS_SYS_LINKAT] = user_linkat,
    [OS_SYS_SYMLINKAT] = user_symlinkat,
    [OS_SYS_READLINKAT] = user_readlinkat,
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
    [OS_SYS_GETDENTS] = sys_getdents,
    [OS_SYS_EXIT] = sys_exit,
    [OS_SYS_YIELD] = sys_yield,
    [OS_SYS_WAITPID] = sys_waitpid,
    [OS_SYS_SYNC] = sys_sync,
    [OS_SYS_FSYNC] = sys_fsync,
    [OS_SYS_FORK] = NULL, /* assembly special case */
    [OS_SYS_EXECV] = user_execv,
    [OS_SYS_REBOOT] = sys_reboot,
    [OS_SYS_CLOCK_GETTIME] = sys_clock_gettime,
    [OS_SYS_PIPE] = sys_pipe,
    [OS_SYS_POLL] = sys_poll,
    [OS_SYS_SOCKET] = net_socket_open,
    [OS_SYS_SOCKET_BIND] = net_socket_bind,
    [OS_SYS_SOCKET_LISTEN] = net_socket_listen,
    [OS_SYS_SOCKET_CONNECT] = net_socket_connect,
    [OS_SYS_SOCKET_ACCEPT] = net_socket_accept,
    [OS_SYS_SOCKET_SENDTO] = net_socket_sendto,
    [OS_SYS_SOCKET_RECVFROM] = net_socket_recvfrom,
    [OS_SYS_SOCKET_SHUTDOWN] = net_socket_shutdown,
    [OS_SYS_SOCKET_NAME] = net_socket_name,
    [OS_SYS_SOCKET_OPTION] = net_socket_option,
    [OS_SYS_TIMER_CREATE] = sys_timer_create,
    [OS_SYS_TIMER_SETTIME] = sys_timer_settime,
    [OS_SYS_TIMER_GETTIME] = sys_timer_gettime,
    [OS_SYS_TIMER_DELETE] = sys_timer_delete,
    [OS_SYS_TIMER_GETOVERRUN] = sys_timer_getoverrun,
    [OS_SYS_SETITIMER] = sys_setitimer,
    [OS_SYS_GETITIMER] = sys_getitimer,
    [OS_SYS_FSTAT] = sys_fstat,
    [OS_SYS_UUID_CONFIG] = user_uuid_config,
    [OS_SYS_USB_SCAN] = sys_usb_scan,
    [OS_SYS_USB_UNPLUG] = user_usb_unplug,
    [OS_SYS_TTY_GETATTR] = user_tty_getattr,
    [OS_SYS_TTY_SETATTR] = user_tty_setattr,
    [OS_SYS_TTY_GETSIZE] = user_tty_getsize,
    [OS_SYS_TTY_SETSIZE] = user_tty_setsize,
    [OS_SYS_EXECVE] = user_execve,
    [OS_SYS_NET_PING] = net_ping,
    [OS_SYS_UDP_OPEN] = net_udp_open,
    [OS_SYS_UDP_SENDTO] = net_udp_sendto,
    [OS_SYS_UDP_RECVFROM] = net_udp_recvfrom,
    [OS_SYS_NET_GET_INFO] = net_get_info,
    [OS_SYS_NET_SET_CONFIG] = net_set_config,
    [OS_SYS_NET_IF_GET] = net_if_get,
    [OS_SYS_NET_IF_REPLACE] = net_if_replace,
    [OS_SYS_NET_ROUTE_QUERY] = net_route_query,
    [OS_SYS_UDP_OPEN_BOUND] = net_udp_open_bound,
    [OS_SYS_TCP_CONNECT_BOUND] = net_tcp_connect_bound,
    [OS_SYS_TCP_LISTEN_BOUND] = net_tcp_listen_bound,
    [OS_SYS_NET_PROBE_ADDRESS_IF] = net_probe_address_if,
    [OS_SYS_NET_PROBE_ADDRESS] = net_probe_address,
    [OS_SYS_SLEEP_MS] = sys_sleep_ms,
    [OS_SYS_SLEEP_NS] = sys_sleep_ns,
    [OS_SYS_TIMER_TEST] = sys_timer_test,
    [OS_SYS_TIMER_LAZY_TEST] = sys_timer_lazy_test,
    [OS_SYS_WAIT_TEST] = sys_wait_test,
    [OS_SYS_WAIT_WAKE] = sys_wait_test_wake,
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
    [OS_SYS_BRK] = sys_brk,
    [OS_SYS_MMAP] = sys_mmap,
    [OS_SYS_MUNMAP] = sys_munmap,
    [OS_SYS_FCNTL] = sys_fcntl,
    [OS_SYS_FLOCK] = sys_flock,
    [OS_SYS_SIGPROCMASK] = sys_sigprocmask,
};
