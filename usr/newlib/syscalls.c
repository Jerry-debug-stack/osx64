/*
 * newlib OS interface for osx64.
 *
 * This file is compiled with newlib's headers, not the native headers.
 * Raw syscall stubs are the __os_sys_* symbols from usr/pub/sysapi.asm.
 */

#include <errno.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <limits.h>
#include <locale.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/times.h>
#include <termios.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

/* newlib reentrant covers use a global errno and then copy it into the
 * caller's _reent.  Direct libc calls use the errno macro (_reent).  Set
 * both so both paths observe the failure. */
#undef errno
extern int errno;

#include "uerror.h"
#include "exec_args.h"
#include "user_layout.h"

extern int __os_sys_open(const char *, int, int);
extern int __os_sys_openat(int, const char *, int, int);
extern int __os_sys_fstatat(int, const char *, void *, int);
extern int __os_sys_fchmod(int, int);
extern int __os_sys_utimensat(int, const char *, const void *, int);
extern int __os_sys_futimens(int, const void *);
extern int __os_sys_unlinkat(int, const char *, int);
extern int __os_sys_mkdirat(int, const char *, int);
extern int __os_sys_renameat(int, const char *, int, const char *);
extern int __os_sys_faccessat(int, const char *, int, int);
extern int __os_sys_linkat(int, const char *, int, const char *, int);
extern int __os_sys_symlinkat(const char *, int, const char *);
extern int __os_sys_readlinkat(int, const char *, char *, size_t);
extern long __os_sys_read(int, void *, size_t);
extern long __os_sys_write(int, const void *, size_t);
extern int __os_sys_close(int);
extern int __os_sys_poll(struct pollfd *, unsigned int, int);
extern int __os_sys_socket(int, int, int);
extern int __os_sys_socket_bind(int, const struct sockaddr *, socklen_t);
extern int __os_sys_socket_listen(int, int);
extern int __os_sys_socket_connect(int, const struct sockaddr *, socklen_t);
extern int __os_sys_socket_accept(int, struct sockaddr *, socklen_t *);
extern int __os_sys_socket_sendto(int, const void *, size_t, int, const struct sockaddr *,
                                  socklen_t);
extern int __os_sys_socket_recvfrom(int, void *, size_t, int, struct sockaddr *, socklen_t *);
extern int __os_sys_socket_shutdown(int, int);
extern int __os_sys_socket_name(int, struct sockaddr *, socklen_t *, int);
extern int __os_sys_socket_option(int, int, int, void *, socklen_t *, int);
extern long __os_sys_lseek(int, long, int);
extern int __os_sys_ftruncate(int, long);
extern int __os_sys_truncate(const char *, long);
extern int __os_sys_mkdir(const char *, int);
extern int __os_sys_rmdir(const char *);
extern int __os_sys_unlink(const char *);
extern int __os_sys_rename(const char *, const char *);
extern int __os_sys_chdir(const char *);
extern int __os_sys_getcwd(char *, size_t);
extern int __os_sys_dup(int);
extern int __os_sys_dup2(int, int);
extern int __os_sys_pipe(int[2]);
extern int __os_sys_fstat(int, void *);
extern int __os_sys_getrandom(void *, size_t);
extern int __os_sys_fcntl(int, int, uintptr_t);
extern int __os_sys_flock(int, int);
extern int __os_sys_brk(uint64_t);
extern intptr_t __os_sys_mmap(void *, size_t, int, int, int, off_t);
extern int __os_sys_munmap(void *, size_t);
extern int __os_sys_fork(void);
extern int __os_sys_execve(const char *, char *const[], char *const[]);
extern int __os_sys_waitpid_posix(int, int *, int);
extern int __os_sys_kill(int, int);
extern uintptr_t __os_sys_signal(int, uintptr_t);
extern uintptr_t __os_sys_signal_get(int);
extern int __os_sys_sigprocmask(int, uint32_t, uint32_t *);
extern int __os_sys_getpid(void);
extern int __os_sys_getdents(int, void *, size_t);
extern int __os_sys_link(const char *, const char *);
extern int __os_sys_symlink(const char *, const char *);
extern int __os_sys_readlink(const char *, char *, size_t);
extern int __os_sys_lstat(const char *, void *);
extern int __os_sys_sync(void);
extern int __os_sys_fsync(int fd);
extern int __os_sys_getppid(void);
extern int __os_sys_tty_getattr(int, void *);
extern int __os_sys_tty_getsize(int, void *);
extern int __os_sys_tty_setsize(int, const void *);
extern int __os_sys_tty_setattr(int, const void *);
extern int __os_sys_clock_gettime(void *);
extern int __os_sys_clock_getmonotonic(void *);
extern int __os_sys_clock_settime(const void *);
extern int __os_sys_timer_create(int, int, int, uint64_t *);
extern int __os_sys_timer_settime(uint64_t, int, const void *, void *);
extern int __os_sys_timer_gettime(uint64_t, void *);
extern int __os_sys_timer_delete(uint64_t);
extern int __os_sys_timer_getoverrun(uint64_t);
extern int __os_sys_setitimer(int, const void *, void *);
extern int __os_sys_getitimer(int, void *);
extern int __os_sys_get_cpu_time(uint64_t *, uint64_t *, uint64_t *, uint64_t *);
extern int __os_sys_mknodat(int, const char *, int, uint32_t);
extern int __os_sys_fchmodat(int, const char *, int, int);
extern int __os_sys_setsid(void);
extern int __os_sys_getsid(int);
extern int __os_sys_getpgrp(void);
extern int __os_sys_setpgid(int, int);
extern int __os_sys_tcgetpgrp(int);
extern int __os_sys_tcsetpgrp(int, int);
extern int __os_sys_chroot(const char *);
extern int __os_sys_sleep_ms(uint32_t);
extern int __os_sys_sleep_ns(uint64_t);
extern void __os_sys_exit(int) __attribute__((noreturn));

/* osx64 kernel stat_t; keep in sync with include/fs/fs.h. */
typedef struct {
    uint64_t block_size;
    uint64_t file_size;
    uint32_t mode;
    uint32_t _pad0;
    uint64_t dev;
    uint64_t ino;
    uint64_t rdev;
    uint64_t blksize;
    uint64_t blocks;
    int64_t atime_sec;
    int64_t mtime_sec;
    int64_t ctime_sec;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
    uint32_t _pad1;
} raw_stat_t;

typedef struct {
    uint64_t tv_sec;
    uint64_t tv_nsec;
} raw_timespec_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} raw_os_timespec_t;

typedef struct {
    raw_os_timespec_t it_value;
    raw_os_timespec_t it_interval;
} raw_os_itimerspec_t;

typedef struct {
    int64_t it_value_sec;
    int64_t it_value_usec;
    int64_t it_interval_sec;
    int64_t it_interval_usec;
} raw_os_itimerval_t;

typedef struct {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_lflag;
    unsigned char c_cc[16];
} raw_termios_t;

/* osx64 open(2) values; newlib has a different set in fcntl.h. */
#define OS_O_ACCMODE 00000003
#define OS_O_CREAT 00000100
#define OS_O_EXCL 00000200
#define OS_O_NOCTTY 00000400
#define OS_O_TRUNC 00001000
#define OS_O_APPEND 00002000
#define OS_O_NONBLOCK 00004000
#define OS_O_SYNC 00010000
#define OS_O_DIRECTORY 00200000
#define OS_O_NOFOLLOW 00400000
#define OS_O_CLOEXEC 02000000

/* crt0 calls this after publishing environ and before application ctors. */
void __os_locale_init(void)
{
    setlocale(LC_CTYPE, "C-UTF-8");
}

static int os_errno(int result)
{
    switch (result) {
        case OS_ERR_INVALID:
            return EINVAL;
        case OS_ERR_BAD_ADDRESS:
            return EFAULT;
        case OS_ERR_NO_MEMORY:
            return ENOMEM;
        case OS_ERR_NOT_FOUND:
            return ENOENT;
        case OS_ERR_EXISTS:
            return EEXIST;
        case OS_ERR_BAD_FD:
            return EBADF;
        case OS_ERR_NOT_DIR:
            return ENOTDIR;
        case OS_ERR_IS_DIR:
            return EISDIR;
        case OS_ERR_BUSY:
            return EBUSY;
        case OS_ERR_READ_ONLY:
            return EROFS;
        case OS_ERR_NO_SPACE:
            return ENOSPC;
        case OS_ERR_TIMEOUT:
            return ETIMEDOUT;
        case OS_ERR_INTERRUPTED:
            return EINTR;
        case OS_ERR_AGAIN:
            return EAGAIN;
        case OS_ERR_UNAVAILABLE:
            return ENODEV;
        case OS_ERR_BAD_FORMAT:
            return ENOEXEC;
        case OS_ERR_TRUNCATED:
            return EOVERFLOW;
        case OS_ERR_NET_UNREACH:
            return ENETUNREACH;
        case OS_ERR_CONN_RESET:
            return ECONNRESET;
        case OS_ERR_ICMP:
            return EHOSTUNREACH;
        case OS_ERR_TOO_LARGE:
            return EOVERFLOW;
        case OS_ERR_ADDR_IN_USE:
            return EADDRINUSE;
        case OS_ERR_NO_CHILD:
            return ECHILD;
        case OS_ERR_UNSUPPORTED:
            return ENOTSUP;
        case OS_ERR_AF_UNSUPPORTED:
            return EAFNOSUPPORT;
        case OS_ERR_INVALID_ENCODING:
            return EILSEQ;
        case OS_ERR_NAME_TOO_LONG:
            return ENAMETOOLONG;
        case OS_ERR_TOO_MANY_FILES:
            return EMFILE;
        case OS_ERR_NOT_EMPTY:
            return ENOTEMPTY;
        case OS_ERR_CROSS_DEVICE:
            return EXDEV;
        case OS_ERR_TOO_MANY_LINKS:
            return EMLINK;
        case OS_ERR_NOT_PERMITTED:
            return EPERM;
        case OS_ERR_ACCESS:
            return EACCES;
        case OS_ERR_NO_DEVICE:
            return ENXIO;
        case OS_ERR_SPIPE:
            return ESPIPE;
        case OS_ERR_NO_PROCESS:
            return ESRCH;
        case OS_ERR_SYMLINK_LOOP:
            return ELOOP;
        case OS_ERR_IN_PROGRESS:
            return EINPROGRESS;
        case OS_ERR_ALREADY:
            return EALREADY;
        case OS_ERR_BROKEN_PIPE:
            return EPIPE;
        default:
            return EIO;
    }
}

static void set_errno(int value)
{
    errno = value;
    *__errno() = value;
}

static int failed(int result)
{
    set_errno(os_errno(result));
    return -1;
}

int poll(struct pollfd *fds, nfds_t count, int timeout_ms)
{
    if (count > 64) {
        set_errno(EINVAL);
        return -1;
    }
    int result = __os_sys_poll(fds, (unsigned int)count, timeout_ms);
    return result < 0 ? failed(result) : result;
}

/* select(2) is a compatibility view over the kernel poll primitive.  The
 * kernel has no separate select entry and should not grow one: all of its
 * pollable objects already report readiness through poll. */
int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout)
{
    if (nfds < 0 || nfds > 64 || nfds > FD_SETSIZE) {
        set_errno(EINVAL);
        return -1;
    }

    int timeout_ms;
    if (!timeout) {
        timeout_ms = -1;
    } else {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0 || timeout->tv_usec >= 1000000) {
            set_errno(EINVAL);
            return -1;
        }
        if (timeout->tv_sec > INT_MAX / 1000)
            timeout_ms = INT_MAX;
        else {
            long long ms = (long long)timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000;
            timeout_ms = ms > INT_MAX ? INT_MAX : (int)ms;
        }
    }

    struct pollfd pollfds[64];
    int map[64];
    unsigned int count = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short events = 0;
        if (readfds && FD_ISSET(fd, readfds))
            events |= POLLIN;
        if (writefds && FD_ISSET(fd, writefds))
            events |= POLLOUT;
        if (exceptfds && FD_ISSET(fd, exceptfds))
            events |= POLLPRI;
        if (!events)
            continue;
        pollfds[count].fd = fd;
        pollfds[count].events = events;
        pollfds[count].revents = 0;
        map[count] = fd;
        count++;
    }

    int result = poll(pollfds, count, timeout_ms);
    if (result < 0)
        return -1;

    if (readfds)
        FD_ZERO(readfds);
    if (writefds)
        FD_ZERO(writefds);
    if (exceptfds)
        FD_ZERO(exceptfds);

    int ready = 0;
    bool bad_fd = false;
    for (unsigned int i = 0; i < count; i++) {
        short revents = pollfds[i].revents;
        int fd = map[i];
        if (revents & POLLNVAL) {
            bad_fd = true;
            continue;
        }
        bool fd_ready = false;
        if (readfds && (revents & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(fd, readfds);
            fd_ready = true;
        }
        if (writefds && (revents & (POLLOUT | POLLERR))) {
            FD_SET(fd, writefds);
            fd_ready = true;
        }
        if (exceptfds && (revents & POLLPRI)) {
            FD_SET(fd, exceptfds);
            fd_ready = true;
        }
        if (fd_ready)
            ready++;
    }

    if (bad_fd) {
        set_errno(EBADF);
        return -1;
    }
    return ready;
}

int socket(int domain, int type, int protocol)
{
    int result = __os_sys_socket(domain, type, protocol);
    return result < 0 ? failed(result) : result;
}

int bind(int fd, const struct sockaddr *address, socklen_t length)
{
    int result = __os_sys_socket_bind(fd, address, length);
    return result < 0 ? failed(result) : result;
}

int listen(int fd, int backlog)
{
    int result = __os_sys_socket_listen(fd, backlog);
    return result < 0 ? failed(result) : result;
}

int connect(int fd, const struct sockaddr *address, socklen_t length)
{
    int result = __os_sys_socket_connect(fd, address, length);
    return result < 0 ? failed(result) : result;
}

int accept(int fd, struct sockaddr *address, socklen_t *length)
{
    int result = __os_sys_socket_accept(fd, address, length);
    return result < 0 ? failed(result) : result;
}

ssize_t sendto(int fd, const void *data, size_t length, int flags, const struct sockaddr *address,
               socklen_t address_length)
{
    int result = __os_sys_socket_sendto(fd, data, length, flags, address, address_length);
    return result < 0 ? failed(result) : result;
}

ssize_t send(int fd, const void *data, size_t length, int flags)
{
    return sendto(fd, data, length, flags, NULL, 0);
}

ssize_t recvfrom(int fd, void *data, size_t length, int flags, struct sockaddr *address,
                 socklen_t *address_length)
{
    int result = __os_sys_socket_recvfrom(fd, data, length, flags, address, address_length);
    return result < 0 ? failed(result) : result;
}

ssize_t recv(int fd, void *data, size_t length, int flags)
{
    return recvfrom(fd, data, length, flags, NULL, NULL);
}

int shutdown(int fd, int how)
{
    int result = __os_sys_socket_shutdown(fd, how);
    return result < 0 ? failed(result) : result;
}

int getsockname(int fd, struct sockaddr *address, socklen_t *length)
{
    int result = __os_sys_socket_name(fd, address, length, 0);
    return result < 0 ? failed(result) : result;
}

int getpeername(int fd, struct sockaddr *address, socklen_t *length)
{
    int result = __os_sys_socket_name(fd, address, length, 1);
    return result < 0 ? failed(result) : result;
}

int setsockopt(int fd, int level, int option, const void *value, socklen_t length)
{
    int result = __os_sys_socket_option(fd, level, option, (void *)value, &length, 1);
    return result < 0 ? failed(result) : result;
}

int getsockopt(int fd, int level, int option, void *value, socklen_t *length)
{
    int result = __os_sys_socket_option(fd, level, option, value, length, 0);
    if (result < 0)
        return failed(result);
    if (level == SOL_SOCKET && option == SO_ERROR) {
        int code = *(int *)value;
        if (code < 0)
            *(int *)value = os_errno(code);
    }
    return 0;
}

uint16_t htons(uint16_t value)
{
    return __builtin_bswap16(value);
}
uint16_t ntohs(uint16_t value)
{
    return __builtin_bswap16(value);
}
uint32_t htonl(uint32_t value)
{
    return __builtin_bswap32(value);
}
uint32_t ntohl(uint32_t value)
{
    return __builtin_bswap32(value);
}

int inet_pton(int family, const char *text, void *address)
{
    if (family != AF_INET) {
        set_errno(EAFNOSUPPORT);
        return -1;
    }
    if (!text || !address) {
        set_errno(EFAULT);
        return -1;
    }
    unsigned char bytes[4];
    const char *p = text;
    for (int part = 0; part < 4; part++) {
        unsigned value = 0, digits = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10U + (unsigned)(*p++ - '0');
            if (++digits > 3 || value > 255)
                return 0;
        }
        if (!digits)
            return 0;
        bytes[part] = (unsigned char)value;
        if (part < 3) {
            if (*p++ != '.')
                return 0;
        } else if (*p)
            return 0;
    }
    memcpy(address, bytes, sizeof(bytes));
    return 1;
}

char *inet_ntop(int family, const void *address, char *text, socklen_t length)
{
    if (family != AF_INET) {
        set_errno(EAFNOSUPPORT);
        return NULL;
    }
    if (!address || !text) {
        set_errno(EFAULT);
        return NULL;
    }
    if (length < INET_ADDRSTRLEN) {
        set_errno(ENOSPC);
        return NULL;
    }
    const unsigned char *p = address;
    snprintf(text, length, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
    return text;
}

static int map_open_flags(int flags)
{
    int result = flags & O_ACCMODE;

    if (flags & O_CREAT)
        result |= OS_O_CREAT;
    if (flags & O_EXCL)
        result |= OS_O_EXCL;
    if (flags & O_NOCTTY)
        result |= OS_O_NOCTTY;
    if (flags & O_TRUNC)
        result |= OS_O_TRUNC;
    if (flags & O_APPEND)
        result |= OS_O_APPEND;
    if (flags & O_NONBLOCK)
        result |= OS_O_NONBLOCK;
    if (flags & O_SYNC)
        result |= OS_O_SYNC;
    if (flags & O_DIRECTORY)
        result |= OS_O_DIRECTORY;
    if (flags & O_NOFOLLOW)
        result |= OS_O_NOFOLLOW;
    if (flags & O_CLOEXEC)
        result |= OS_O_CLOEXEC;
    return result;
}

static int map_os_flags_to_newlib(int flags)
{
    int result = flags & OS_O_ACCMODE;
    if (flags & OS_O_APPEND)
        result |= O_APPEND;
    if (flags & OS_O_NONBLOCK)
        result |= O_NONBLOCK;
    if (flags & OS_O_SYNC)
        result |= O_SYNC;
    if (flags & OS_O_DIRECTORY)
        result |= O_DIRECTORY;
    if (flags & OS_O_NOFOLLOW)
        result |= O_NOFOLLOW;
    return result;
}

static int map_newlib_status_flags(int flags)
{
    int result = 0;
    if (flags & O_APPEND)
        result |= OS_O_APPEND;
    if (flags & O_NONBLOCK)
        result |= OS_O_NONBLOCK;
    if (flags & O_SYNC)
        result |= OS_O_SYNC;
    return result;
}

static mode_t current_umask = 022;

int open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    if (flags & O_CREAT)
        mode &= ~current_umask;
    int result = __os_sys_open(path, map_open_flags(flags), mode);
    return result < 0 ? failed(result) : result;
}

int openat(int dirfd, const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    if (flags & O_CREAT)
        mode &= ~current_umask;
    int result = __os_sys_openat(dirfd, path, map_open_flags(flags), mode);
    return result < 0 ? failed(result) : result;
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev)
{
    mode = (mode & S_IFMT) | ((mode & 07777) & ~current_umask);
    int result = __os_sys_mknodat(dirfd, path, (int)mode, (uint32_t)dev);
    return result < 0 ? failed(result) : result;
}

int mknod(const char *path, mode_t mode, dev_t dev)
{
    return mknodat(AT_FDCWD, path, mode, dev);
}

int mkfifo(const char *path, mode_t mode)
{
    return mknod(path, S_IFIFO | (mode & 07777), 0);
}

int mkfifoat(int dirfd, const char *path, mode_t mode)
{
    return mknodat(dirfd, path, S_IFIFO | (mode & 07777), 0);
}

int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
    int result = __os_sys_utimensat(dirfd, path, times, flags);
    return result < 0 ? failed(result) : result;
}

int futimens(int fd, const struct timespec times[2])
{
    int result = __os_sys_futimens(fd, times);
    return result < 0 ? failed(result) : result;
}

int fchmod(int fd, mode_t mode)
{
    int result = __os_sys_fchmod(fd, (int)mode);
    return result < 0 ? failed(result) : result;
}

int chmod(const char *path, mode_t mode)
{
    int result = __os_sys_fchmodat(AT_FDCWD, path, (int)mode, 0);
    return result < 0 ? failed(result) : result;
}

int fchmodat(int dirfd, const char *path, mode_t mode, int flags)
{
    int result = __os_sys_fchmodat(dirfd, path, (int)mode, flags);
    return result < 0 ? failed(result) : result;
}

int unlinkat(int dirfd, const char *path, int flags)
{
    int result = __os_sys_unlinkat(dirfd, path, flags);
    return result < 0 ? failed(result) : result;
}

int mkdirat(int dirfd, const char *path, mode_t mode)
{
    mode &= ~current_umask;
    int result = __os_sys_mkdirat(dirfd, path, (int)mode);
    return result < 0 ? failed(result) : result;
}

int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
    int result = __os_sys_renameat(olddirfd, oldpath, newdirfd, newpath);
    return result < 0 ? failed(result) : result;
}

int faccessat(int dirfd, const char *path, int mode, int flags)
{
    int result = __os_sys_faccessat(dirfd, path, mode, flags);
    return result < 0 ? failed(result) : result;
}

int uname(struct utsname *u)
{
    if (!u) {
        set_errno(EFAULT);
        return -1;
    }
    memset(u, 0, sizeof(*u));
    strcpy(u->sysname, "osx64");
    strcpy(u->nodename, "osx64");
    strcpy(u->release, "0.1");
    strcpy(u->version, "osx64");
    strcpy(u->machine, "x86_64");
    strcpy(u->domainname, "local");
    return 0;
}

int gethostname(char *name, size_t len)
{
    if (!name || len == 0) {
        set_errno(EINVAL);
        return -1;
    }
    const char *host = "osx64";
    size_t n = strlen(host);
    if (n >= len)
        n = len - 1;
    memcpy(name, host, n);
    name[n] = '\0';
    return 0;
}

int sethostname(const char *name, size_t len)
{
    (void)name;
    (void)len;
    return 0;
}

long pathconf(const char *path, int name)
{
    (void)path;
    switch (name) {
        case _PC_LINK_MAX:
            return 127;
        case _PC_MAX_CANON:
            return 255;
        case _PC_MAX_INPUT:
            return 255;
        case _PC_NAME_MAX:
            return 255;
        case _PC_PATH_MAX:
            return 4096;
        case _PC_PIPE_BUF:
            return 512;
        case _PC_CHOWN_RESTRICTED:
            return 1;
        case _PC_NO_TRUNC:
            return 1;
        case _PC_VDISABLE:
            return 0;
        default:
            set_errno(EINVAL);
            return -1;
    }
}

long fpathconf(int fd, int name)
{
    (void)fd;
    return pathconf("", name);
}

int access(const char *path, int mode)
{
    return faccessat(AT_FDCWD, path, mode, 0);
}

uid_t getuid(void)
{
    return 0;
}

uid_t geteuid(void)
{
    return 0;
}

gid_t getgid(void)
{
    return 0;
}

gid_t getegid(void)
{
    return 0;
}

/* C/C++ startup arrays.  The linker defines these weak symbols even when
 * there are no constructors/destructors. */
extern void (*__preinit_array_start[])(void) __attribute__((weak));
extern void (*__preinit_array_end[])(void) __attribute__((weak));
extern void (*__init_array_start[])(void) __attribute__((weak));
extern void (*__init_array_end[])(void) __attribute__((weak));
extern void (*__fini_array_start[])(void) __attribute__((weak));
extern void (*__fini_array_end[])(void) __attribute__((weak));

void __libc_init_array(void)
{
    for (void (**fn)(void) = __preinit_array_start; fn < __preinit_array_end; fn++)
        (*fn)();
    for (void (**fn)(void) = __init_array_start; fn < __init_array_end; fn++)
        (*fn)();
}

void __libc_fini_array(void)
{
    for (void (**fn)(void) = __fini_array_end; fn > __fini_array_start;) {
        --fn;
        (*fn)();
    }
}

int issetugid(void)
{
    /* osx64 has no setuid binaries or privilege transition. */
    return 0;
}

/* The first toolchain has no dynamic loader.  Linker/gcc plugin support is
 * disabled, but some upstream tests probe these symbols; fail cleanly. */
void *dlopen(const char *filename, int flags)
{
    (void)filename;
    (void)flags;
    return NULL;
}

void *dlsym(void *handle, const char *symbol)
{
    (void)handle;
    (void)symbol;
    return NULL;
}

int dlclose(void *handle)
{
    (void)handle;
    return -1;
}

char *dlerror(void)
{
    return (char *)"dynamic loading is not supported";
}

int getpriority(int which, id_t who)
{
    (void)which;
    (void)who;
    return 0;
}

int setpriority(int which, id_t who, int prio)
{
    (void)which;
    (void)who;
    (void)prio;
    return 0;
}

/* osx64 has no accounting-based resource limits.  Keep the POSIX soft/hard
 * pair per process and use the real system ceilings as the initial hard
 * limits.  RLIMIT_NOFILE is the one hard ceiling that cannot grow past the
 * fixed fd table. */
#define OS_RLIMIT_NOFILE_MAX 64

static struct rlimit process_limits[RLIMIT_NLIMITS] = {
    [RLIMIT_CPU] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_FSIZE] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_DATA] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_STACK] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_CORE] = {0, 0},
    [RLIMIT_RSS] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_NPROC] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_NOFILE] = {OS_RLIMIT_NOFILE_MAX, OS_RLIMIT_NOFILE_MAX},
    [RLIMIT_MEMLOCK] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_AS] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_LOCKS] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_SIGPENDING] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_MSGQUEUE] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_NICE] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_RTPRIO] = {RLIM_INFINITY, RLIM_INFINITY},
    [RLIMIT_RTTIME] = {RLIM_INFINITY, RLIM_INFINITY},
};

int getrlimit(int resource, struct rlimit *rlim)
{
    if (!rlim || resource < 0 || resource >= RLIMIT_NLIMITS) {
        set_errno(EINVAL);
        return -1;
    }
    *rlim = process_limits[resource];
    return 0;
}

int setrlimit(int resource, const struct rlimit *rlim)
{
    if (!rlim || resource < 0 || resource >= RLIMIT_NLIMITS || rlim->rlim_cur > rlim->rlim_max) {
        set_errno(EINVAL);
        return -1;
    }
    if (resource == RLIMIT_NOFILE && rlim->rlim_max > OS_RLIMIT_NOFILE_MAX) {
        set_errno(EINVAL);
        return -1;
    }
    /* All processes run as root and there is no resource accounting yet.
     * Accept the value within the concrete system ceiling. */
    process_limits[resource] = *rlim;
    return 0;
}

int getrusage(int who, struct rusage *usage)
{
    (void)who;
    if (!usage) {
        set_errno(EINVAL);
        return -1;
    }
    memset(usage, 0, sizeof(*usage));
    return 0;
}

size_t confstr(int name, char *buf, size_t len)
{
    const char *value;
    switch (name) {
        case _CS_PATH:
            value = "/bin:/usr/bin:/usr/local/bin";
            break;
        case _CS_GNU_LIBC_VERSION:
            value = "newlib 4.6.0";
            break;
        case _CS_GNU_LIBPTHREAD_VERSION:
            value = "none";
            break;
        case _CS_POSIX_V7_ILP32_OFF32_CFLAGS:
        case _CS_POSIX_V7_ILP32_OFF32_LDFLAGS:
        case _CS_POSIX_V7_ILP32_OFF32_LIBS:
        case _CS_POSIX_V7_ILP32_OFFBIG_CFLAGS:
        case _CS_POSIX_V7_ILP32_OFFBIG_LDFLAGS:
        case _CS_POSIX_V7_ILP32_OFFBIG_LIBS:
        case _CS_POSIX_V7_LP64_OFF64_CFLAGS:
        case _CS_POSIX_V7_LP64_OFF64_LDFLAGS:
        case _CS_POSIX_V7_LP64_OFF64_LIBS:
        case _CS_POSIX_V7_LPBIG_OFFBIG_CFLAGS:
        case _CS_POSIX_V7_LPBIG_OFFBIG_LDFLAGS:
        case _CS_POSIX_V7_LPBIG_OFFBIG_LIBS:
        case _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS:
        case _CS_POSIX_V7_THREADS_CFLAGS:
        case _CS_POSIX_V7_THREADS_LDFLAGS:
        case _CS_V7_ENV:
            value = "";
            break;
        default:
            set_errno(EINVAL);
            return 0;
    }
    size_t needed = strlen(value) + 1;
    if (buf && len) {
        size_t copy = needed < len ? needed : len;
        memcpy(buf, value, copy - 1);
        buf[copy - 1] = '\0';
    }
    return needed;
}

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    /* memptr is declared nonnull; POSIX leaves a null pointer undefined. */
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
        return EINVAL;
    void *memory = memalign(alignment, size ? size : 1);
    if (!memory)
        return ENOMEM;
    *memptr = memory;
    return 0;
}

int setuid(uid_t uid)
{
    if (uid == 0)
        return 0;
    set_errno(EPERM);
    return -1;
}

int seteuid(uid_t uid)
{
    return setuid(uid);
}

int setgid(gid_t gid)
{
    if (gid == 0)
        return 0;
    set_errno(EPERM);
    return -1;
}

int setegid(gid_t gid)
{
    return setgid(gid);
}

int setreuid(uid_t ruid, uid_t euid)
{
    if ((ruid == 0 || ruid == (uid_t)-1) && (euid == 0 || euid == (uid_t)-1))
        return 0;
    set_errno(EPERM);
    return -1;
}

int setregid(gid_t rgid, gid_t egid)
{
    if ((rgid == 0 || rgid == (gid_t)-1) && (egid == 0 || egid == (gid_t)-1))
        return 0;
    set_errno(EPERM);
    return -1;
}

int getgroups(int size, gid_t list[])
{
    (void)list;
    if (size < 0) {
        set_errno(EINVAL);
        return -1;
    }
    return 0;
}

int setgroups(int size, const gid_t list[])
{
    (void)list;
    if (size < 0) {
        set_errno(EINVAL);
        return -1;
    }
    if (size > 0) {
        set_errno(EPERM);
        return -1;
    }
    return 0;
}

int creat(const char *path, mode_t mode)
{
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int read(int fd, void *buffer, size_t count)
{
    long result = __os_sys_read(fd, buffer, count);
    if (result < 0)
        return failed((int)result);
    if (result > INT32_MAX) {
        set_errno(EOVERFLOW);
        return -1;
    }
    return (int)result;
}

int write(int fd, const void *buffer, size_t count)
{
    long result = __os_sys_write(fd, buffer, count);
    if (result < 0)
        return failed((int)result);
    if (result > INT32_MAX) {
        set_errno(EOVERFLOW);
        return -1;
    }
    return (int)result;
}

int close(int fd)
{
    int result = __os_sys_close(fd);
    return result < 0 ? failed(result) : result;
}

off_t lseek(int fd, off_t offset, int whence)
{
    long result = __os_sys_lseek(fd, (long)offset, whence);
    return result < 0 ? (off_t)failed((int)result) : (off_t)result;
}

static void raw_stat_to_stat(const raw_stat_t *raw, struct stat *status)
{
    memset(status, 0, sizeof(*status));
    status->st_dev = (dev_t)raw->dev;
    status->st_ino = (ino_t)raw->ino;
    status->st_mode = (mode_t)raw->mode;
    status->st_nlink = (nlink_t)raw->nlink;
    status->st_uid = (uid_t)raw->uid;
    status->st_gid = (gid_t)raw->gid;
    status->st_rdev = (dev_t)raw->rdev;
    status->st_size = (off_t)raw->file_size;
    status->st_blksize = (blksize_t)(raw->blksize ? raw->blksize : 4096);
    status->st_blocks = (blkcnt_t)raw->blocks;
    status->st_atim.tv_sec = (time_t)raw->atime_sec;
    status->st_atim.tv_nsec = (long)raw->atime_nsec;
    status->st_mtim.tv_sec = (time_t)raw->mtime_sec;
    status->st_mtim.tv_nsec = (long)raw->mtime_nsec;
    status->st_ctim.tv_sec = (time_t)raw->ctime_sec;
    status->st_ctim.tv_nsec = (long)raw->ctime_nsec;
}

static struct passwd root_passwd = {
    .pw_name = (char *)"root",
    .pw_passwd = (char *)"x",
    .pw_uid = 0,
    .pw_gid = 0,
    .pw_gecos = (char *)"root",
    .pw_dir = (char *)"/root",
    .pw_shell = (char *)"/bin/osh",
};

static struct group root_group = {
    .gr_name = (char *)"root",
    .gr_passwd = (char *)"x",
    .gr_gid = 0,
    .gr_mem = NULL,
};

struct passwd *getpwuid(uid_t uid)
{
    return uid == 0 ? &root_passwd : NULL;
}

struct passwd *getpwnam(const char *name)
{
    return name && strcmp(name, "root") == 0 ? &root_passwd : NULL;
}

struct group *getgrgid(gid_t gid)
{
    return gid == 0 ? &root_group : NULL;
}

struct group *getgrnam(const char *name)
{
    return name && strcmp(name, "root") == 0 ? &root_group : NULL;
}

char *getlogin(void)
{
    return (char *)"root";
}

static int root_uid_allowed(uid_t uid)
{
    return uid == 0 || uid == (uid_t)-1;
}

static int root_gid_allowed(gid_t gid)
{
    return gid == 0 || gid == (gid_t)-1;
}

int chown(const char *path, uid_t owner, gid_t group)
{
    if (!root_uid_allowed(owner) || !root_gid_allowed(group)) {
        set_errno(EINVAL);
        return -1;
    }
    struct stat status;
    return stat(path, &status);
}

int fchown(int fd, uid_t owner, gid_t group)
{
    if (!root_uid_allowed(owner) || !root_gid_allowed(group)) {
        set_errno(EINVAL);
        return -1;
    }
    struct stat status;
    return fstat(fd, &status);
}

int lchown(const char *path, uid_t owner, gid_t group)
{
    if (!root_uid_allowed(owner) || !root_gid_allowed(group)) {
        set_errno(EINVAL);
        return -1;
    }
    struct stat status;
    return lstat(path, &status);
}

int fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags)
{
    if (!root_uid_allowed(owner) || !root_gid_allowed(group)) {
        set_errno(EINVAL);
        return -1;
    }
    struct stat status;
    return fstatat(dirfd, path, &status, flags);
}

int fstat(int fd, struct stat *status)
{
    if (!status) {
        set_errno(EFAULT);
        return -1;
    }

    raw_stat_t raw;
    int result = __os_sys_fstat(fd, &raw);
    if (result < 0)
        return failed(result);
    raw_stat_to_stat(&raw, status);
    return 0;
}

int fstatat(int dirfd, const char *path, struct stat *status, int flags)
{
    if (!status) {
        set_errno(EFAULT);
        return -1;
    }
    raw_stat_t raw;
    int result = __os_sys_fstatat(dirfd, path, &raw, flags);
    if (result < 0)
        return failed(result);
    raw_stat_to_stat(&raw, status);
    return 0;
}

int symlink(const char *target, const char *link_path)
{
    int result = __os_sys_symlink(target, link_path);
    return result < 0 ? failed(result) : result;
}

int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags)
{
    int result = __os_sys_linkat(olddirfd, oldpath, newdirfd, newpath, flags);
    return result < 0 ? failed(result) : result;
}

int symlinkat(const char *target, int newdirfd, const char *linkpath)
{
    int result = __os_sys_symlinkat(target, newdirfd, linkpath);
    return result < 0 ? failed(result) : result;
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t size)
{
    int result = __os_sys_readlinkat(dirfd, path, buf, size);
    return result < 0 ? (ssize_t)failed(result) : (ssize_t)result;
}

ssize_t readlink(const char *path, char *buf, size_t size)
{
    int result = __os_sys_readlink(path, buf, size);
    return result < 0 ? (ssize_t)failed(result) : (ssize_t)result;
}

int lstat(const char *path, struct stat *status)
{
    if (!status) {
        set_errno(EFAULT);
        return -1;
    }
    raw_stat_t raw;
    int result = __os_sys_lstat(path, &raw);
    if (result < 0)
        return failed(result);
    raw_stat_to_stat(&raw, status);
    return 0;
}

int stat(const char *path, struct stat *status)
{
    return fstatat(AT_FDCWD, path, status, 0);
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    void *arg;
    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (request == TIOCSWINSZ) {
        if (!arg) {
            set_errno(EFAULT);
            return -1;
        }
        struct winsize *ws = arg;
        struct {
            uint16_t rows;
            uint16_t columns;
        } size = {ws->ws_row, ws->ws_col};
        int result = __os_sys_tty_setsize(fd, &size);
        if (result < 0)
            return failed(result);
        return 0;
    }
    if (request == TIOCGWINSZ) {
        if (!arg) {
            set_errno(EFAULT);
            return -1;
        }
        struct {
            uint16_t rows;
            uint16_t columns;
        } size;
        int result = __os_sys_tty_getsize(fd, &size);
        if (result < 0)
            return failed(result);
        struct winsize *ws = arg;
        ws->ws_row = size.rows;
        ws->ws_col = size.columns;
        ws->ws_xpixel = 0;
        ws->ws_ypixel = 0;
        return 0;
    }
    set_errno(ENOTTY);
    return -1;
}

char *ttyname(int fd)
{
    static char name[] = "/dev/tty";
    if (!isatty(fd)) {
        set_errno(ENOTTY);
        return NULL;
    }
    return name;
}

int ttyname_r(int fd, char *buf, size_t len)
{
    if (!buf || len == 0) {
        set_errno(EINVAL);
        return -1;
    }
    if (!isatty(fd)) {
        set_errno(ENOTTY);
        return -1;
    }
    if (len < sizeof("/dev/tty")) {
        set_errno(ERANGE);
        return -1;
    }
    strcpy(buf, "/dev/tty");
    return 0;
}

int isatty(int fd)
{
    raw_termios_t settings;
    if (__os_sys_tty_getattr(fd, &settings) == 0)
        return 1;
    set_errno(ENOTTY);
    return 0;
}

int tcgetattr(int fd, struct termios *settings)
{
    if (!settings) {
        set_errno(EFAULT);
        return -1;
    }

    raw_termios_t raw;
    int result = __os_sys_tty_getattr(fd, &raw);
    if (result < 0)
        return failed(result);

    memset(settings, 0, sizeof(*settings));
    settings->c_iflag = raw.c_iflag;
    settings->c_oflag = raw.c_oflag;
    settings->c_lflag = raw.c_lflag;
    for (int i = 0; i < 16; i++)
        settings->c_cc[i] = raw.c_cc[i];
    settings->c_ispeed = B38400;
    settings->c_ospeed = B38400;
    return 0;
}

int tcsetattr(int fd, int actions, const struct termios *settings)
{
    if (!settings || (actions != TCSANOW && actions != TCSADRAIN && actions != TCSAFLUSH)) {
        set_errno(EINVAL);
        return -1;
    }
    if ((settings->c_lflag & ~(ICANON | ECHO | ISIG | ECHOE | ECHOK | ECHOCTL | IEXTEN | NOFLSH)) ||
        (settings->c_iflag & ~(ICRNL | INLCR | IGNCR)) || (settings->c_oflag & ~(OPOST | ONLCR))) {
        set_errno(EINVAL);
        return -1;
    }

    raw_termios_t raw;
    memset(&raw, 0, sizeof(raw));
    raw.c_iflag = settings->c_iflag;
    raw.c_oflag = settings->c_oflag;
    raw.c_lflag = settings->c_lflag;
    for (int i = 0; i < 16; i++)
        raw.c_cc[i] = settings->c_cc[i];
    int result = __os_sys_tty_setattr(fd, &raw);
    return result < 0 ? failed(result) : result;
}

static char *heap_end = (char *)USER_HEAP_START;

void *mmap(void *address, size_t length, int prot, int flags, int fd, off_t offset)
{
    intptr_t result = __os_sys_mmap(address, length, prot, flags, fd, offset);
    if (result < 0) {
        failed((int)result);
        return MAP_FAILED;
    }
    return (void *)result;
}

int munmap(void *address, size_t length)
{
    int result = __os_sys_munmap(address, length);
    return result < 0 ? failed(result) : 0;
}

int brk(void *addr)
{
    uintptr_t target = (uintptr_t)addr;
    if (target < USER_HEAP_START || target > USER_HEAP_END) {
        set_errno(ENOMEM);
        return -1;
    }
    int result = __os_sys_brk(target);
    if (result < 0)
        return failed(result);
    heap_end = (char *)target;
    return 0;
}

void *sbrk(ptrdiff_t increment)
{
    char *previous = heap_end;
    if (increment == 0)
        return previous;

    if (increment > 0) {
        if ((uint64_t)increment > USER_HEAP_END - (uint64_t)heap_end) {
            set_errno(ENOMEM);
            return (void *)-1;
        }
    } else {
        uint64_t decrease = (uint64_t)(-(increment + 1)) + 1;
        if (decrease > (uint64_t)heap_end - USER_HEAP_START) {
            set_errno(ENOMEM);
            return (void *)-1;
        }
    }

    if (brk((void *)((uintptr_t)heap_end + increment)) < 0)
        return (void *)-1;
    return previous;
}

int getentropy(void *buffer, size_t length)
{
    if (length > 256) {
        set_errno(EIO);
        return -1;
    }
    if (!buffer && length) {
        set_errno(EFAULT);
        return -1;
    }
    if (!length)
        return 0;

    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done;
        if (chunk > 256)
            chunk = 256;
        int result = __os_sys_getrandom((char *)buffer + done, chunk);
        if (result <= 0) {
            set_errno(EIO);
            return -1;
        }
        done += (size_t)result;
    }
    return 0;
}

int gettimeofday(struct timeval *__restrict time, void *__restrict timezone)
{
    (void)timezone;
    if (!time) {
        set_errno(EINVAL);
        return -1;
    }

    raw_timespec_t now;
    int result = __os_sys_clock_gettime(&now);
    if (result < 0)
        return failed(result);

    time->tv_sec = (time_t)now.tv_sec;
    time->tv_usec = (suseconds_t)(now.tv_nsec / 1000);
    return 0;
}

int clock_gettime(clockid_t clock_id, struct timespec *time)
{
    if (!time) {
        set_errno(EFAULT);
        return -1;
    }

    raw_timespec_t now;
    int result;
    switch (clock_id) {
        case CLOCK_REALTIME:
            result = __os_sys_clock_gettime(&now);
            break;
        case CLOCK_MONOTONIC:
            result = __os_sys_clock_getmonotonic(&now);
            break;
        default:
            set_errno(EINVAL);
            return -1;
    }
    if (result < 0)
        return failed(result);

    time->tv_sec = (time_t)now.tv_sec;
    time->tv_nsec = (long)now.tv_nsec;
    return 0;
}

int clock_getres(clockid_t clock_id, struct timespec *resolution)
{
    switch (clock_id) {
        case CLOCK_REALTIME:
        case CLOCK_MONOTONIC:
            if (resolution) {
                resolution->tv_sec = 0;
                resolution->tv_nsec = 1; /* HPET clock source */
            }
            return 0;
        default:
            set_errno(EINVAL);
            return -1;
    }
}

long sysconf(int name)
{
    switch (name) {
        case _SC_CLK_TCK:
            return 5000;
        case _SC_OPEN_MAX:
            return 64;
        case _SC_PAGESIZE:
            return 4096;
        case _SC_ARG_MAX:
            return EXEC_ARG_PUBLIC_MAX;
        case _SC_CHILD_MAX:
            return 256;
        case _SC_NGROUPS_MAX:
            return 0;
        case _SC_STREAM_MAX:
            return 64;
        case _SC_TZNAME_MAX:
            return 255;
        case _SC_LINE_MAX:
            return 2048;
        case _SC_LOGIN_NAME_MAX:
            return 255;
        case _SC_HOST_NAME_MAX:
            return 255;
        case _SC_SYMLOOP_MAX:
            return 40;
        case _SC_VERSION:
            return 200809L;
        case _SC_2_VERSION:
            return 200809L;
        default:
            set_errno(EINVAL);
            return -1;
    }
}

int __os_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns, uint64_t *child_user_ns,
                      uint64_t *child_sys_ns)
{
    int result = __os_sys_get_cpu_time(self_user_ns, self_sys_ns, child_user_ns, child_sys_ns);
    return result < 0 ? failed(result) : result;
}

clock_t times(struct tms *buffer)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return (clock_t)-1;
    uint64_t self_user = 0, self_sys = 0;
    uint64_t child_user = 0, child_sys = 0;
    if (__os_get_cpu_time(&self_user, &self_sys, &child_user, &child_sys) < 0)
        return (clock_t)-1;
    if (buffer) {
        memset(buffer, 0, sizeof(*buffer));
        buffer->tms_utime = (clock_t)(self_user / 200000);
        buffer->tms_stime = (clock_t)(self_sys / 200000);
        buffer->tms_cutime = (clock_t)(child_user / 200000);
        buffer->tms_cstime = (clock_t)(child_sys / 200000);
    }
    return (clock_t)((uint64_t)now.tv_sec * 5000 + (uint64_t)now.tv_nsec / 200000);
}

int clock_settime(clockid_t clock_id, const struct timespec *tp)
{
    (void)clock_id;
    if (!tp) {
        set_errno(EFAULT);
        return -1;
    }
    struct {
        int64_t sec;
        int64_t nsec;
    } raw = {tp->tv_sec, tp->tv_nsec};
    int result = __os_sys_clock_settime(&raw);
    return result < 0 ? failed(result) : result;
}

int clock_nanosleep(clockid_t clock_id, int flags, const struct timespec *request,
                    struct timespec *remaining)
{
    if (!request || request->tv_sec < 0 || request->tv_nsec < 0 ||
        request->tv_nsec >= 1000000000L || (flags & ~TIMER_ABSTIME) ||
        (clock_id != CLOCK_MONOTONIC && clock_id != CLOCK_REALTIME))
        return EINVAL;
    if (remaining) {
        remaining->tv_sec = 0;
        remaining->tv_nsec = 0;
    }

    uint64_t delta_ns;
    if (flags & TIMER_ABSTIME) {
        struct timespec now;
        if (clock_gettime(clock_id, &now) != 0)
            return errno;
        int64_t target = (int64_t)request->tv_sec * 1000000000LL + request->tv_nsec;
        int64_t current = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
        if (target <= current)
            return 0;
        delta_ns = (uint64_t)(target - current);
    } else {
        delta_ns = (uint64_t)request->tv_sec * 1000000000ULL + (uint64_t)request->tv_nsec;
    }
    if (!delta_ns)
        return 0;
    int result = __os_sys_sleep_ns(delta_ns);
    return result < 0 ? errno : 0;
}

int nanosleep(const struct timespec *request, struct timespec *remaining)
{
    int error = clock_nanosleep(CLOCK_MONOTONIC, 0, request, remaining);
    if (!error)
        return 0;
    set_errno(error);
    return -1;
}

unsigned int sleep(unsigned int seconds)
{
    if (!seconds)
        return 0;
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return seconds;
    struct timespec request = {.tv_sec = seconds, .tv_nsec = 0};
    if (nanosleep(&request, NULL) == 0)
        return 0;
    if (errno != EINTR)
        return seconds;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return seconds;

    uint64_t total_ns = (uint64_t)seconds * 1000000000ULL;
    uint64_t elapsed_sec = (uint64_t)(now.tv_sec - start.tv_sec);
    int64_t elapsed_nsec = (int64_t)now.tv_nsec - (int64_t)start.tv_nsec;
    uint64_t elapsed_ns = elapsed_sec * 1000000000ULL;
    if (elapsed_nsec >= 0)
        elapsed_ns += (uint64_t)elapsed_nsec;
    else
        elapsed_ns -= (uint64_t)(-elapsed_nsec);
    if (elapsed_ns >= total_ns)
        return 0;
    return (unsigned int)((total_ns - elapsed_ns + 999999999ULL) / 1000000000ULL);
}

int usleep(useconds_t useconds)
{
    if (useconds >= 1000000U) {
        set_errno(EINVAL);
        return -1;
    }
    struct timespec request = {
        .tv_sec = 0,
        .tv_nsec = (long)useconds * 1000L,
    };
    return nanosleep(&request, NULL);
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
    mode &= ~current_umask;
    int result = __os_sys_mkdir(path, (int)mode);
    return result < 0 ? failed(result) : result;
}

int rename(const char *old_path, const char *new_path)
{
    int result = __os_sys_rename(old_path, new_path);
    return result < 0 ? failed(result) : result;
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

int dup(int fd)
{
    int result = __os_sys_dup(fd);
    return result < 0 ? failed(result) : result;
}

int dup2(int old_fd, int new_fd)
{
    int result = __os_sys_dup2(old_fd, new_fd);
    return result < 0 ? failed(result) : result;
}

int pipe(int fds[2])
{
    int result = __os_sys_pipe(fds);
    return result < 0 ? failed(result) : result;
}

int truncate(const char *path, off_t length)
{
    int result = __os_sys_truncate(path, (long)length);
    return result < 0 ? failed(result) : result;
}

int ftruncate(int fd, off_t length)
{
    int result = __os_sys_ftruncate(fd, (long)length);
    return result < 0 ? failed(result) : result;
}

pid_t fork(void)
{
    int result = __os_sys_fork();
    return result < 0 ? (pid_t)failed(result) : result;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    int result = __os_sys_execve(path, argv, envp);
    return result < 0 ? failed(result) : result;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    int result = __os_sys_waitpid_posix((int)pid, status, options);
    return result < 0 ? (pid_t)failed(result) : result;
}

int execv(const char *path, char *const argv[])
{
    extern char **environ;
    int result = __os_sys_execve(path, argv, environ);
    return result < 0 ? failed(result) : result;
}

int execvp(const char *file, char *const argv[])
{
    extern char **environ;
    if (!file || !*file) {
        set_errno(ENOENT);
        return -1;
    }
    if (strchr(file, '/'))
        return execv(file, argv);

    const char *path = getenv("PATH");
    if (!path)
        path = "/bin:/usr/bin:/usr/local/bin";
    int saw_eacces = 0;
    for (;;) {
        const char *end = strchr(path, ':');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        char candidate[PATH_MAX];
        if (len + strlen(file) + 2 >= sizeof(candidate)) {
            if (!end)
                break;
            path = end + 1;
            continue;
        }
        if (len == 0) {
            snprintf(candidate, sizeof(candidate), "./%s", file);
        } else {
            memcpy(candidate, path, len);
            candidate[len] = '/';
            strcpy(candidate + len + 1, file);
        }
        execve(candidate, argv, environ);
        int err = errno;
        if (err == EACCES)
            saw_eacces = 1;
        else if (err != ENOENT && err != ENOTDIR)
            return -1;
        if (!end)
            break;
        path = end + 1;
    }
    set_errno(saw_eacces ? EACCES : ENOENT);
    return -1;
}
pid_t wait(int *status)
{
    int result = __os_sys_waitpid_posix(-1, status, 0);
    return result < 0 ? (pid_t)failed(result) : result;
}

char *basename(char *path)
{
    if (!path || !*path)
        return (char *)".";
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/')
        path[--length] = '\0';
    if (length == 1 && path[0] == '/')
        return path;
    char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int realpath_append(char *out, size_t *out_len, const char *name)
{
    size_t n = strlen(name);
    size_t need = *out_len + (n ? n + 1 : 0);
    if (need > PATH_MAX - 1) {
        set_errno(ENAMETOOLONG);
        return -1;
    }
    if (n == 0)
        return 0;
    if (*out_len > 1)
        out[(*out_len)++] = '/';
    memcpy(out + *out_len, name, n);
    *out_len += n;
    out[*out_len] = '\0';
    return 0;
}

static void realpath_parent(char *out, size_t *out_len)
{
    while (*out_len > 1 && out[*out_len - 1] == '/')
        out[--*out_len] = '\0';
    while (*out_len > 1 && out[*out_len - 1] != '/')
        out[--*out_len] = '\0';
    while (*out_len > 1 && out[*out_len - 1] == '/')
        out[--*out_len] = '\0';
    out[*out_len] = '\0';
}

char *realpath(const char *path, char *resolved)
{
    char *out = resolved;
    char *work;
    size_t out_len = 0;
    int links = 0;

    if (!path || !*path) {
        set_errno(ENOENT);
        return NULL;
    }
    if (!out) {
        out = malloc(PATH_MAX);
        if (!out) {
            set_errno(ENOMEM);
            return NULL;
        }
    }
    work = malloc(PATH_MAX);
    if (!work) {
        if (!resolved)
            free(out);
        set_errno(ENOMEM);
        return NULL;
    }

    if (path[0] == '/') {
        out[0] = '/';
        out[1] = '\0';
        out_len = 1;
    } else {
        if (!getcwd(out, PATH_MAX)) {
            free(work);
            if (!resolved)
                free(out);
            return NULL;
        }
        out_len = strlen(out);
        if (out_len == 0 || out_len >= PATH_MAX) {
            free(work);
            if (!resolved)
                free(out);
            set_errno(ENAMETOOLONG);
            return NULL;
        }
    }
    if (strlen(path) >= PATH_MAX) {
        free(work);
        if (!resolved)
            free(out);
        set_errno(ENAMETOOLONG);
        return NULL;
    }
    strcpy(work, path);

    for (;;) {
        char *p = work;
        bool restarted = false;

        while (*p) {
            while (*p == '/')
                p++;
            if (!*p)
                break;

            char *start = p;
            while (*p && *p != '/')
                p++;
            size_t n = (size_t)(p - start);
            char name[PATH_MAX];
            if (n >= sizeof(name)) {
                free(work);
                if (!resolved)
                    free(out);
                set_errno(ENAMETOOLONG);
                return NULL;
            }
            memcpy(name, start, n);
            name[n] = '\0';
            bool more = *p == '/';

            if (strcmp(name, ".") == 0) {
                continue;
            }
            if (strcmp(name, "..") == 0) {
                realpath_parent(out, &out_len);
                continue;
            }

            char candidate[PATH_MAX];
            size_t base_len = out_len;
            if (base_len + n + 2 > sizeof(candidate)) {
                free(work);
                if (!resolved)
                    free(out);
                set_errno(ENAMETOOLONG);
                return NULL;
            }
            memcpy(candidate, out, base_len);
            size_t clen = base_len;
            if (clen != 1 || out[0] != '/')
                candidate[clen++] = '/';
            memcpy(candidate + clen, name, n);
            clen += n;
            candidate[clen] = '\0';

            struct stat st;
            if (lstat(candidate, &st) < 0) {
                free(work);
                if (!resolved)
                    free(out);
                return NULL;
            }
            if (S_ISLNK(st.st_mode)) {
                if (++links > 40) {
                    free(work);
                    if (!resolved)
                        free(out);
                    set_errno(ELOOP);
                    return NULL;
                }
                char target[PATH_MAX];
                ssize_t got = readlink(candidate, target, sizeof(target) - 1);
                if (got < 0) {
                    free(work);
                    if (!resolved)
                        free(out);
                    return NULL;
                }
                target[got] = '\0';
                const char *remaining = p;
                size_t tlen = (size_t)got;
                size_t rlen = strlen(remaining);
                if (tlen + rlen + 2 > PATH_MAX) {
                    free(work);
                    if (!resolved)
                        free(out);
                    set_errno(ENAMETOOLONG);
                    return NULL;
                }
                char next[PATH_MAX];
                size_t pos = 0;
                memcpy(next, target, tlen);
                pos = tlen;
                if (rlen) {
                    if (pos && next[pos - 1] != '/')
                        next[pos++] = '/';
                    memcpy(next + pos, remaining, rlen + 1);
                } else {
                    next[pos] = '\0';
                }
                if (target[0] == '/') {
                    out[0] = '/';
                    out[1] = '\0';
                    out_len = 1;
                }
                strcpy(work, next);
                restarted = true;
                break;
            }

            if (more && !S_ISDIR(st.st_mode)) {
                free(work);
                if (!resolved)
                    free(out);
                set_errno(ENOTDIR);
                return NULL;
            }
            if (realpath_append(out, &out_len, name) < 0) {
                free(work);
                if (!resolved)
                    free(out);
                return NULL;
            }
        }
        if (!restarted)
            break;
    }

    free(work);
    return out;
}

char *dirname(char *path)
{
    if (!path || !*path)
        return (char *)".";
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/')
        path[--length] = '\0';
    char *slash = strrchr(path, '/');
    if (!slash)
        return (char *)".";
    if (slash == path)
        return path;
    while (slash > path && slash[-1] == '/')
        slash--;
    *slash = '\0';
    return path;
}

mode_t umask(mode_t mask)
{
    mode_t previous = current_umask;
    current_umask = mask & 0777;
    return previous;
}

void sync(void)
{
    __os_sys_sync();
}

/* A release must not be published if a device failed to flush.  POSIX sync()
 * is void, so programs that need that guarantee use this OS extension. */
int os_sync(void)
{
    int result = __os_sys_sync();
    return result < 0 ? failed(result) : result;
}

int fsync(int fd)
{
    int result = __os_sys_fsync(fd);
    return result < 0 ? failed(result) : result;
}

int getdents(int fd, void *dirp, size_t count)
{
    int result = __os_sys_getdents(fd, dirp, count);
    return result < 0 ? failed(result) : result;
}

#define OS_POPEN_MAX 8
static struct {
    FILE *fp;
    pid_t pid;
} popen_table[OS_POPEN_MAX];

FILE *popen(const char *cmd, const char *type)
{
    if (!cmd || !type || (type[0] != 'r' && type[0] != 'w')) {
        set_errno(EINVAL);
        return NULL;
    }
    int fds[2];
    if (pipe(fds) < 0)
        return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        if (type[0] == 'r') {
            dup2(fds[1], STDOUT_FILENO);
        } else {
            dup2(fds[0], STDIN_FILENO);
        }
        close(fds[0]);
        close(fds[1]);
        char *const argv[] = {(char *)"sh", (char *)"-c", (char *)cmd, NULL};
        execvp(argv[0], argv);
        _exit(127);
    }
    int fd = type[0] == 'r' ? fds[0] : fds[1];
    close(type[0] == 'r' ? fds[1] : fds[0]);
    FILE *fp = fdopen(fd, type);
    if (!fp) {
        close(fd);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    for (int i = 0; i < OS_POPEN_MAX; i++) {
        if (!popen_table[i].fp) {
            popen_table[i].fp = fp;
            popen_table[i].pid = pid;
            return fp;
        }
    }
    fclose(fp);
    waitpid(pid, NULL, 0);
    set_errno(EMFILE);
    return NULL;
}

int pclose(FILE *fp)
{
    pid_t pid = -1;
    for (int i = 0; i < OS_POPEN_MAX; i++) {
        if (popen_table[i].fp == fp) {
            pid = popen_table[i].pid;
            popen_table[i].fp = NULL;
            popen_table[i].pid = 0;
            break;
        }
    }
    if (pid < 0) {
        set_errno(EINVAL);
        return -1;
    }
    fclose(fp);
    int status;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return status;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
    if (act && (act->sa_mask || act->sa_flags)) {
        set_errno(EINVAL);
        return -1;
    }
    uintptr_t previous =
        act ? __os_sys_signal(sig, (uintptr_t)act->sa_handler) : __os_sys_signal_get(sig);
    if (previous == (uintptr_t)SIG_ERR) {
        set_errno(EINVAL);
        return -1;
    }
    if (oldact) {
        oldact->sa_handler = (_sig_func_ptr)previous;
        oldact->sa_mask = 0;
        oldact->sa_flags = 0;
    }
    return 0;
}

int kill(pid_t pid, int signal_number)
{
    int result = __os_sys_kill(pid, signal_number);
    if (result == OS_ERR_NOT_FOUND) {
        set_errno(ESRCH);
        return -1;
    }
    return result < 0 ? failed(result) : result;
}

_sig_func_ptr signal(int signum, _sig_func_ptr handler)
{
    uintptr_t previous = __os_sys_signal(signum, (uintptr_t)handler);
    if (previous == (uintptr_t)SIG_ERR) {
        set_errno(EINVAL);
        return SIG_ERR;
    }
    return (_sig_func_ptr)previous;
}

int raise(int signum)
{
    return kill(getpid(), signum);
}

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
    uint32_t mask = set ? (uint32_t)*set : 0;
    uint32_t old = 0;
    int kernel_how = set ? how : -1;
    int result = __os_sys_sigprocmask(kernel_how, mask, oldset ? &old : NULL);
    if (result < 0)
        return failed(result);
    if (oldset)
        *oldset = (sigset_t)old;
    return 0;
}

pid_t getpid(void)
{
    return __os_sys_getpid();
}

pid_t getppid(void)
{
    return __os_sys_getppid();
}
pid_t getpgrp(void)
{
    return (pid_t)__os_sys_getpgrp();
}

int setpgid(pid_t pid, pid_t pgid)
{
    int result = __os_sys_setpgid((int)pid, (int)pgid);
    return result < 0 ? failed(result) : result;
}

pid_t setsid(void)
{
    int result = __os_sys_setsid();
    return result < 0 ? failed(result) : (pid_t)result;
}

pid_t getsid(pid_t pid)
{
    int result = __os_sys_getsid((int)pid);
    return result < 0 ? failed(result) : (pid_t)result;
}

pid_t tcgetpgrp(int fd)
{
    int result = __os_sys_tcgetpgrp(fd);
    return result < 0 ? failed(result) : (pid_t)result;
}

int tcsetpgrp(int fd, pid_t pgid)
{
    int result = __os_sys_tcsetpgrp(fd, (int)pgid);
    return result < 0 ? failed(result) : 0;
}

int link(const char *old_path, const char *new_path)
{
    int result = __os_sys_link(old_path, new_path);
    return result < 0 ? failed(result) : result;
}

int flock(int fd, int operation)
{
    int result = __os_sys_flock(fd, operation);
    if (result < 0)
        return failed(result);
    return result;
}

int fcntl(int fd, int command, ...)
{
    uintptr_t argument = 0;
    switch (command) {
        case F_SETFD:
        case F_SETFL:
        case F_SETOWN:
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            va_list args;
            va_start(args, command);
            argument = (uintptr_t)(unsigned int)va_arg(args, int);
            va_end(args);
            break;
        }
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW: {
            va_list args;
            va_start(args, command);
            argument = (uintptr_t)va_arg(args, void *);
            va_end(args);
            break;
        }
        default:
            break;
    }
    if (command == F_SETFL)
        argument = (uintptr_t)map_newlib_status_flags((int)argument);

    int result = __os_sys_fcntl(fd, command, argument);
    if (result < 0)
        return failed(result);
    if (command == F_GETFL)
        return map_os_flags_to_newlib(result);
    return result;
}

void _exit(int status)
{
    __os_sys_exit(status);
    for (;;) {
    }
}

int chroot(const char *path)
{
    int result = __os_sys_chroot(path);
    return result < 0 ? failed(result) : result;
}

static int raw_timespec_from_newlib(const struct timespec *in, raw_os_timespec_t *out)
{
    if (!in || in->tv_sec < 0 || in->tv_nsec < 0 || in->tv_nsec >= 1000000000L) {
        set_errno(EINVAL);
        return -1;
    }
    out->tv_sec = in->tv_sec;
    out->tv_nsec = in->tv_nsec;
    return 0;
}

static void timedate_from_raw(const raw_os_timespec_t *in, struct timespec *out)
{
    out->tv_sec = in->tv_sec;
    out->tv_nsec = in->tv_nsec;
}

int timer_create(clockid_t clock_id, struct sigevent *__restrict evp, timer_t *__restrict timerid)
{
    if (!evp || !timerid) {
        set_errno(EINVAL);
        return -1;
    }
    if (evp->sigev_notify == SIGEV_THREAD) {
        set_errno(ENOTSUP);
        return -1;
    }
    int result = __os_sys_timer_create((int)clock_id, evp->sigev_notify, evp->sigev_signo,
                                       (uint64_t *)timerid);
    return result < 0 ? failed(result) : result;
}

int timer_settime(timer_t timerid, int flags, const struct itimerspec *__restrict new_value,
                  struct itimerspec *__restrict old_value)
{
    if (!new_value) {
        set_errno(EINVAL);
        return -1;
    }
    raw_os_itimerspec_t n, o;
    if (raw_timespec_from_newlib(&new_value->it_value, &n.it_value) < 0 ||
        raw_timespec_from_newlib(&new_value->it_interval, &n.it_interval) < 0)
        return -1;
    int result = __os_sys_timer_settime((uint64_t)timerid, flags, &n, old_value ? &o : NULL);
    if (result < 0)
        return failed(result);
    if (old_value) {
        timedate_from_raw(&o.it_value, &old_value->it_value);
        timedate_from_raw(&o.it_interval, &old_value->it_interval);
    }
    return 0;
}

int timer_gettime(timer_t timerid, struct itimerspec *value)
{
    if (!value) {
        set_errno(EINVAL);
        return -1;
    }
    raw_os_itimerspec_t raw;
    int result = __os_sys_timer_gettime((uint64_t)timerid, &raw);
    if (result < 0)
        return failed(result);
    timedate_from_raw(&raw.it_value, &value->it_value);
    timedate_from_raw(&raw.it_interval, &value->it_interval);
    return 0;
}

int timer_delete(timer_t timerid)
{
    int result = __os_sys_timer_delete((uint64_t)timerid);
    return result < 0 ? failed(result) : result;
}

int timer_getoverrun(timer_t timerid)
{
    int result = __os_sys_timer_getoverrun((uint64_t)timerid);
    return result < 0 ? failed(result) : result;
}

static void itimerval_from_raw(const raw_os_itimerval_t *raw, struct itimerval *out)
{
    out->it_value.tv_sec = raw->it_value_sec;
    out->it_value.tv_usec = raw->it_value_usec;
    out->it_interval.tv_sec = raw->it_interval_sec;
    out->it_interval.tv_usec = raw->it_interval_usec;
}

int setitimer(int which, const struct itimerval *new_value, struct itimerval *old_value)
{
    if (!new_value) {
        set_errno(EINVAL);
        return -1;
    }
    raw_os_itimerval_t n = {
        .it_value_sec = new_value->it_value.tv_sec,
        .it_value_usec = new_value->it_value.tv_usec,
        .it_interval_sec = new_value->it_interval.tv_sec,
        .it_interval_usec = new_value->it_interval.tv_usec,
    };
    raw_os_itimerval_t o;
    int result = __os_sys_setitimer(which, &n, old_value ? &o : NULL);
    if (result < 0)
        return failed(result);
    if (old_value)
        itimerval_from_raw(&o, old_value);
    return 0;
}

int getitimer(int which, struct itimerval *value)
{
    if (!value) {
        set_errno(EINVAL);
        return -1;
    }
    raw_os_itimerval_t raw;
    int result = __os_sys_getitimer(which, &raw);
    if (result < 0)
        return failed(result);
    itimerval_from_raw(&raw, value);
    return 0;
}

unsigned int alarm(unsigned int seconds)
{
    struct itimerval new_value = {
        .it_interval = {.tv_sec = 0, .tv_usec = 0},
        .it_value = {.tv_sec = (time_t)seconds, .tv_usec = 0},
    };
    struct itimerval old_value;
    if (setitimer(ITIMER_REAL, &new_value, &old_value) < 0)
        return 0;
    unsigned int remaining = (unsigned int)old_value.it_value.tv_sec;
    if (old_value.it_value.tv_usec)
        remaining++;
    return remaining;
}

useconds_t ualarm(useconds_t usec, useconds_t interval)
{
    struct itimerval new_value = {
        .it_interval = {.tv_sec = interval / 1000000, .tv_usec = interval % 1000000},
        .it_value = {.tv_sec = usec / 1000000, .tv_usec = usec % 1000000},
    };
    struct itimerval old_value;
    if (setitimer(ITIMER_REAL, &new_value, &old_value) < 0)
        return 0;
    return (useconds_t)old_value.it_value.tv_sec * 1000000U +
           (useconds_t)old_value.it_value.tv_usec;
}
