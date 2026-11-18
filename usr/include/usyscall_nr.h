#ifndef OS_USER_SYSCALL_NR_H
#define OS_USER_SYSCALL_NR_H

/* Stable int 0x80 ABI numbers. Append new calls; never renumber old calls. */
#define OS_SYS_TIME                    0
#define OS_SYS_OPEN                    1
#define OS_SYS_READ                    2
#define OS_SYS_WRITE                   3
#define OS_SYS_CLOSE                   4
#define OS_SYS_LSEEK                   5
#define OS_SYS_MKDIR                   6
#define OS_SYS_RMDIR                   7
#define OS_SYS_UNLINK                  8
#define OS_SYS_CHDIR                   9
#define OS_SYS_FTRUNCATE              10
#define OS_SYS_TRUNCATE               11
#define OS_SYS_RENAME                 12
#define OS_SYS_DUP                    13
#define OS_SYS_DUP2                   14
#define OS_SYS_GETCWD                 15
#define OS_SYS_MOUNT                  16
#define OS_SYS_UMOUNT                 17
#define OS_SYS_RELOAD_PARTITION       18
#define OS_SYS_GETDENT                19
#define OS_SYS_EXIT                   20
#define OS_SYS_YIELD                  21
#define OS_SYS_WAITPID                22
#define OS_SYS_SYNC                   23
#define OS_SYS_FORK                   24
#define OS_SYS_EXECV                  25 /* no user asm stub: execv uses execve */
#define OS_SYS_REBOOT                 26
#define OS_SYS_CLOCK_GETTIME          27
#define OS_SYS_PIPE                   28
#define OS_SYS_FSTAT                  29
#define OS_SYS_UUID_CONFIG            30
#define OS_SYS_USB_SCAN               31
#define OS_SYS_USB_UNPLUG             32
#define OS_SYS_TTY_GETATTR            33
#define OS_SYS_TTY_SETATTR            34
#define OS_SYS_TTY_GETSIZE            35
#define OS_SYS_EXECVE                 36
#define OS_SYS_NET_PING               37
#define OS_SYS_UDP_OPEN               38
#define OS_SYS_UDP_SENDTO             39
#define OS_SYS_UDP_RECVFROM           40
#define OS_SYS_NET_GET_INFO           41
#define OS_SYS_NET_SET_CONFIG         42
#define OS_SYS_NET_PROBE_ADDRESS      43
#define OS_SYS_SLEEP_MS               44
#define OS_SYS_TCP_CONNECT            45
#define OS_SYS_TCP_SEND               46
#define OS_SYS_TCP_RECV               47
#define OS_SYS_TCP_CLOSE              48
#define OS_SYS_WAITPID_NONBLOCK       49
#define OS_SYS_TERMINATE_CHILD        50
#define OS_SYS_TCP_LISTEN             51
#define OS_SYS_TCP_ACCEPT             52
#define OS_SYS_NET_GET_ERROR          53
#define OS_SYS_TCP_SET_FAILURE_TIMEOUT 54
#define OS_SYS_TCP_GET_STATUS         55
#define OS_SYS_TCP_SHUTDOWN_WRITE     56
#define OS_SYS_TCP_SET_NODELAY        57
#define OS_SYS_TCP_SEND_URGENT        58
#define OS_SYS_UDP_OPEN_EX            59
#define OS_SYS_UDP_PATH_MTU           60
#define OS_SYS_SIGNAL_ACTION          61
#define OS_SYS_KILL                   62
#define OS_SYS_SIGRETURN              63 /* signal trampoline only */
#define OS_SYS_GETPID                 64
#define OS_SYS_GETPGRP                65
#define OS_SYS_SETPGID                66
#define OS_SYS_TTY_GETPGRP            67
#define OS_SYS_TTY_SETPGRP            68
#define OS_SYS_CLOCK_GETMONOTONIC     69
#define OS_SYS_CLOCK_SETTIME          70
#define OS_SYS_GETRANDOM              71
#define OS_SYS_PTY_GETINDEX           72
#define OS_SYS_GETPPID                73
#define OS_SYS_WAITPID_POSIX          74

#define OS_SYS_LIMIT                 128

#endif
