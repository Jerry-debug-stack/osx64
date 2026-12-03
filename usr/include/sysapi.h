#ifndef OS_SYSAPI_H
#define OS_SYSAPI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "uterminal.h"
#include "unet.h"
#include "upoll.h"

typedef int64_t ssize_t;
typedef int64_t loff_t; 
typedef loff_t off_t;

typedef struct dirent {
    uint64_t d_ino;      // inode 号
    uint16_t d_reclen;   // 记录长度
    uint8_t  d_type;     // 文件类型
    char     d_name[];   // 文件名
} dirent_t;

_Static_assert(offsetof(dirent_t, d_name) == 11, "directory entry user ABI layout");

typedef struct utimespec {
    uint64_t tv_sec;  // 秒
    uint64_t   tv_nsec; // 纳秒
} utimespec_t;

typedef struct os_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} os_timespec_t;

typedef struct os_itimerspec {
    os_timespec_t it_value;
    os_timespec_t it_interval;
} os_itimerspec_t;

typedef struct os_itimerval {
    int64_t it_value_sec;
    int64_t it_value_usec;
    int64_t it_interval_sec;
    int64_t it_interval_usec;
} os_itimerval_t;

_Static_assert(sizeof(utimespec_t) == 16, "clock ABI unsigned timespec layout");
_Static_assert(sizeof(os_timespec_t) == 16, "clock ABI timespec layout");
_Static_assert(sizeof(os_itimerspec_t) == 32, "clock ABI itimerspec layout");
_Static_assert(sizeof(os_itimerval_t) == 32, "clock ABI itimerval layout");

typedef struct stat {
    /* Existing fields keep their old meaning; new fields are appended. */
    uint64_t block_size;
    uint64_t file_size;
    uint32_t mode;
    uint32_t _pad0;
    uint64_t dev;
    uint64_t ino;
    uint64_t rdev;
    uint64_t blksize;
    uint64_t blocks;
    int64_t  atime_sec;
    int64_t  mtime_sec;
    int64_t  ctime_sec;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
    uint32_t _pad1;
} stat_t;

_Static_assert(sizeof(stat_t) == 120, "stat user ABI layout");
_Static_assert(offsetof(stat_t, atime_sec) == 64, "stat timestamp ABI offset");

uint64_t time(void);
int open(const char *path, int flags, int mode);
ssize_t read(int fd, char *buf, size_t count);
ssize_t write(int fd, const char *buf, size_t count);
int close(int fd);
int os_poll(os_pollfd_t *fds, uint32_t count, int timeout_ms);
off_t lseek(int fd, off_t offset, int whence);
int mkdir(const char *path, int mode);
int rmdir(const char *path);
int unlink(const char *path);
int chdir(const char *path);
int ftruncate(int fd, off_t length);
int truncate(const char *path, off_t length);
int rename(const char *oldpath, const char *newpath);
int symlink(const char *target, const char *link_path);
ssize_t readlink(const char *path, char *buffer, size_t size);
int lstat(const char *path, stat_t *stat);
int dup(int oldfd);
int dup2(int oldfd, int newfd);
int os_fcntl(int fd, int command, uintptr_t argument);
int getcwd(char *buf, size_t size);
int mount(const char *dev_path,const char *to_path);
/* umount: 0 detached and flushed; negative OS_ERR_* means detachment failed;
 * positive -OS_ERR_* means detached but device cache flush failed. */
int umount(const char *target_path);
int reload_partition(char *target);
/* One directory entry per call: record bytes > 0, 0 at EOF, OS_ERR_* on failure. */
int getdents(int fd, void *dirp, size_t count);
_Noreturn void exit(int exit_status);
void yield(void);
int waitpid(int pid, int *status);
/* 0: child still running; positive: reaped PID; negative OS_ERR_* on failure. */
int waitpid_nonblock(int pid, int *status);
/* Request that a direct user child exit at its next syscall boundary. */
int terminate_child(int pid);
int sync(void);
int fork(void);
/* On failure execv/execve return a negative OS_ERR_* value.
 * On success they replace the caller and do not return. */
/* argv[0] is the executable name; native _user_start strips it for main. */
int execv(const char* path, char* const argv[]);
int execve(const char* path, char* const argv[], char* const envp[]);
int reboot(int cmd);
int clock_gettime(utimespec_t *u);
/* Elapsed-time deadlines use this clock; wall-time corrections do not move it. */
int clock_getmonotonic(utimespec_t *u);
int clock_settime(const utimespec_t *u);
/* Returns 1..256 bytes, 0 for an empty request, or negative OS_ERR_*.
 * Call again to fill larger buffers; no weak fallback is used. */
int getrandom(void *buffer, size_t length);
int sleep_ms(uint32_t milliseconds);
int pipe(int pipe[2]);
int fstat(int fd, stat_t *stat);
int brk(void *addr);
int uuid_config(char *path, char uuid[37], bool read);
int flock(int fd, int operation);
int usb_scan(void);
int usb_unplug(const char *path);
int tty_getattr(int fd, termios_t *settings);
int tty_setattr(int fd, const termios_t *settings);
int tty_getsize(int fd, tty_size_t *size);
int tty_setsize(int fd, const tty_size_t *size);
/* /dev/ptmx claims a free master; this returns its numbered slave slot. */
int pty_getindex(int master_fd);
int net_ping(uint32_t destination, uint32_t timeout_ms);
int udp_open(uint16_t local_port);
/* UDP_OPEN_REUSE permits a duplicate explicit port only if every existing
 * socket on that port was also opened with UDP_OPEN_REUSE. */
int udp_open_ex(uint16_t local_port, uint32_t flags);
int udp_sendto(int fd, const udp_peer_t *peer, const void *data, size_t length);
int udp_path_mtu(uint32_t destination);
int udp_recvfrom(int fd, udp_peer_t *peer, void *data, size_t capacity,
                 uint32_t timeout_ms);
int net_get_error(int fd, net_icmp_error_t *error);
int net_get_info(net_interface_info_t *info);
int net_set_config(const net_ipv4_config_t *config);
int net_if_get(uint32_t ifindex, net_if_info_t *info);
int net_if_replace(uint32_t ifindex, const net_if_config_t *config);
int net_route_query(uint32_t destination, uint32_t local_address,
                    net_route_result_t *result);
int udp_open_bound(uint16_t port, uint32_t flags, uint32_t ifindex,
                   uint32_t local_address);
int tcp_connect_bound(const udp_peer_t *peer, uint32_t local_address,
                      uint32_t timeout_ms);
int tcp_listen_bound(uint16_t port, uint32_t local_address);
int net_probe_address_if(uint32_t ifindex, uint32_t address,
                         uint32_t netmask);
int net_probe_address(uint32_t address, uint32_t netmask);
/* The timeout includes ARP resolution. NET_TIMEOUT_INFINITE disables the
 * caller deadline; the SYN retry policy still fails after
 * NET_TCP_SYN_RETRY_CEILING_MS. */
int tcp_connect(const udp_peer_t *peer, uint32_t timeout_ms);
int tcp_listen(uint16_t port);
int tcp_accept(int listen_fd, udp_peer_t *peer, uint32_t timeout_ms);
/* Set the TCP data retransmission failure deadline for this connection.
 * 0 disables the deadline; nonzero values must be at least
 * NET_TCP_FAILURE_TIMEOUT_MIN_MS. The default is
 * NET_TCP_FAILURE_TIMEOUT_DEFAULT_MS. This is distinct from a call's
 * timeout_ms.
 * Returns 0 or a negative error. */
int tcp_set_failure_timeout(int fd, uint32_t timeout_ms);
/* enabled=1 sends short writes without waiting for earlier data's ACK. */
int tcp_set_nodelay(int fd, int enabled);
/* Query current RTO retries, accepted write backlog and close reason.
 * This is a snapshot; calls blocked on a TCP fd already wake on changes. */
int tcp_get_status(int fd, net_tcp_status_t *status);
/* A positive result is bytes accepted into TCP, not bytes ACKed by the peer.
 * The network thread sends and retransmits accepted bytes. Later writes can
 * join the per-connection buffer; each call accepts at most TCP_SEND_MAX.
 * NET_ERR_TIMEOUT means this call accepted nothing. */
int tcp_send(int fd, const void *data, size_t length, uint32_t timeout_ms);
/* Urgent bytes remain in the ordinary byte stream; get_status reports the
 * receive boundary. See RFC 6093. */
int tcp_send_urgent(int fd, const void *data, size_t length,
                    uint32_t timeout_ms);
int tcp_recv(int fd, void *data, size_t capacity, uint32_t timeout_ms);
/* Send FIN while keeping the fd open for reads. On NET_ERR_TIMEOUT, retry
 * or close(fd)
 * to abort; no second FIN is consumed by a retry. */
int tcp_shutdown_write(int fd, uint32_t timeout_ms);
/* Return 0 after our FIN is ACKed. The kernel keeps a bounded FIN-WAIT-2
 * record if the peer has not closed yet. If our FIN is not ACKed by the
 * caller deadline, NET_ERR_TIMEOUT closes the fd and aborts the connection. */
int tcp_close(int fd, uint32_t timeout_ms);

#endif
