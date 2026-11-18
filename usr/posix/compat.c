#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "uerror.h"

/* POSIX programs link raw syscall stubs, never the native name aliases. */
extern int __os_sys_open(const char *, int, int);
extern ssize_t __os_sys_read(int, char *, size_t);
extern ssize_t __os_sys_write(int, const char *, size_t);
extern int __os_sys_close(int);
extern off_t __os_sys_lseek(int, off_t, int);
extern int __os_sys_dup(int);
extern int __os_sys_dup2(int, int);
extern int __os_sys_pipe(int[2]);
extern int __os_sys_fork(void);
extern int __os_sys_execve(const char *, char *const [], char *const []);
extern int __os_sys_getpid(void);
extern int __os_sys_getppid(void);
extern int __os_sys_chdir(const char *);
extern int __os_sys_getcwd(char *, size_t);
extern int __os_sys_unlink(const char *);
extern int __os_sys_rmdir(const char *);
extern int __os_sys_mkdir(const char *, int);
extern int __os_sys_fstat(int, void *);
extern int __os_sys_kill(int, int);
extern int __os_sys_sleep_ms(uint32_t);
extern sighandler_t __os_sys_signal(int, sighandler_t);
extern int __os_sys_waitpid_posix(int, int *, int);
extern _Noreturn void __os_sys_exit(int);

int errno;
char **environ;

void posix_env_init(char **envp)
{
    environ = envp;
}

static int os_errno(int result)
{
    switch (result) {
    case OS_ERR_INVALID: return EINVAL;
    case OS_ERR_BAD_ADDRESS: return EFAULT;
    case OS_ERR_NO_MEMORY: return ENOMEM;
    case OS_ERR_NOT_FOUND: return ENOENT;
    case OS_ERR_EXISTS: return EEXIST;
    case OS_ERR_BAD_FD: return EBADF;
    case OS_ERR_NOT_DIR: return ENOTDIR;
    case OS_ERR_IS_DIR: return EISDIR;
    case OS_ERR_BUSY: return EBUSY;
    case OS_ERR_READ_ONLY: return EROFS;
    case OS_ERR_NO_SPACE: return ENOSPC;
    case OS_ERR_TIMEOUT: return ETIMEDOUT;
    case OS_ERR_INTERRUPTED: return EINTR;
    case OS_ERR_AGAIN: return EAGAIN;
    case OS_ERR_UNAVAILABLE: return ENODEV;
    case OS_ERR_BAD_FORMAT: return ENOEXEC;
    case OS_ERR_TRUNCATED: return EOVERFLOW;
    case OS_ERR_NET_UNREACH: return ENETUNREACH;
    case OS_ERR_CONN_RESET: return ECONNRESET;
    case OS_ERR_ICMP: return EHOSTUNREACH;
    case OS_ERR_TOO_LARGE: return EOVERFLOW;
    case OS_ERR_ADDR_IN_USE: return EADDRINUSE;
    case OS_ERR_NO_CHILD: return ECHILD;
    case OS_ERR_UNSUPPORTED: return ENOTSUP;
    case OS_ERR_TOO_MANY_FILES: return EMFILE;
    case OS_ERR_NOT_EMPTY: return ENOTEMPTY;
    case OS_ERR_CROSS_DEVICE: return EXDEV;
    case OS_ERR_BROKEN_PIPE: return EPIPE;
    default: return EIO;
    }
}

static int failed(int result)
{
    errno = os_errno(result);
    return -1;
}

int open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    int result = __os_sys_open(path, flags, mode);
    return result < 0 ? failed(result) : result;
}

ssize_t read(int fd, void *buffer, size_t count)
{
    ssize_t result = __os_sys_read(fd, buffer, count);
    return result < 0 ? failed((int)result) : result;
}

ssize_t write(int fd, const void *buffer, size_t count)
{
    ssize_t result = __os_sys_write(fd, buffer, count);
    return result < 0 ? failed((int)result) : result;
}

int close(int fd)
{
    int result = __os_sys_close(fd);
    return result < 0 ? failed(result) : result;
}

off_t lseek(int fd, off_t offset, int whence)
{
    off_t result = __os_sys_lseek(fd, offset, whence);
    return result < 0 ? failed((int)result) : result;
}

int dup(int fd)
{
    int result = __os_sys_dup(fd);
    return result < 0 ? failed(result) : result;
}

int dup2(int oldfd, int newfd)
{
    int result = __os_sys_dup2(oldfd, newfd);
    return result < 0 ? failed(result) : result;
}

int pipe(int fds[2])
{
    int result = __os_sys_pipe(fds);
    return result < 0 ? failed(result) : result;
}

pid_t fork(void)
{
    int result = __os_sys_fork();
    return result < 0 ? failed(result) : result;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    int result = __os_sys_execve(path, argv, envp);
    return result < 0 ? failed(result) : result;
}

int execv(const char *path, char *const argv[])
{
    return execve(path, argv, environ);
}

pid_t getpid(void)
{
    return __os_sys_getpid();
}

pid_t getppid(void)
{
    return __os_sys_getppid();
}

int chdir(const char *path)
{
    int result = __os_sys_chdir(path);
    return result < 0 ? failed(result) : result;
}

char *getcwd(char *buffer, size_t size)
{
    int result = __os_sys_getcwd(buffer, size);
    return result < 0 ? (failed(result), (char *)0) : buffer;
}

int unlink(const char *path)
{
    int result = __os_sys_unlink(path);
    return result < 0 ? failed(result) : result;
}

int rmdir(const char *path)
{
    int result = __os_sys_rmdir(path);
    return result < 0 ? failed(result) : result;
}

int mkdir(const char *path, mode_t mode)
{
    int result = __os_sys_mkdir(path, (int)mode);
    return result < 0 ? failed(result) : result;
}

typedef struct os_raw_stat {
    uint64_t block_size;
    uint64_t file_size;
    uint32_t mode;
} os_raw_stat_t;

int fstat(int fd, struct stat *result)
{
    if (!result) return failed(OS_ERR_BAD_ADDRESS);
    os_raw_stat_t raw;
    int status = __os_sys_fstat(fd, &raw);
    if (status < 0) return failed(status);
    if (raw.block_size && raw.file_size > INT64_MAX / raw.block_size)
        return failed(OS_ERR_TOO_LARGE);
    result->st_mode = raw.mode;
    result->st_size = (off_t)(raw.file_size * raw.block_size);
    result->st_blksize = (int64_t)raw.block_size;
    return 0;
}

int stat(const char *path, struct stat *result)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int status = fstat(fd, result);
    int saved_errno = errno;
    int close_status = close(fd);
    if (status < 0) errno = saved_errno;
    return status < 0 ? -1 : close_status;
}

int kill(pid_t pid, int signal_number)
{
    int result = __os_sys_kill(pid, signal_number);
    if (result == OS_ERR_NOT_FOUND) {
        errno = ESRCH;
        return -1;
    }
    return result < 0 ? failed(result) : result;
}

sighandler_t signal(int signum, sighandler_t handler)
{
    sighandler_t previous = __os_sys_signal(signum, handler);
    if (previous == SIG_ERR) errno = EINVAL;
    return previous;
}

_Noreturn void _exit(int status)
{
    __os_sys_exit(status);
}

unsigned sleep(unsigned seconds)
{
    unsigned remaining = seconds;
    while (remaining) {
        int result = __os_sys_sleep_ms(1000);
        if (result < 0) {
            failed(result);
            return remaining;
        }
        remaining--;
    }
    return 0;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    if (options & ~WNOHANG) return failed(OS_ERR_INVALID);
    int result = __os_sys_waitpid_posix(pid, status, options);
    return result < 0 ? failed(result) : result;
}
