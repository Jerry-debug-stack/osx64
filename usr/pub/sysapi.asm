%include "abi.inc"

global __os_sys_time
global __os_sys_open
global __os_sys_read
global __os_sys_write
global __os_sys_close
global __os_sys_lseek
global __os_sys_mkdir
global __os_sys_rmdir
global __os_sys_unlink
global __os_sys_chdir
global __os_sys_ftruncate
global __os_sys_truncate
global __os_sys_rename
global __os_sys_dup
global __os_sys_dup2
global __os_sys_getcwd
global __os_sys_mount
global __os_sys_umount
global __os_sys_reload_partition
global __os_sys_getdents
global __os_sys_link
global __os_sys_symlink
global __os_sys_readlink
global __os_sys_lstat
global __os_sys_faccessat
global __os_sys_readlinkat
global __os_sys_fchmod
global __os_sys_futimens
global __os_sys_get_cpu_time
global __os_sys_mknodat
global __os_sys_fchmodat
global __os_sys_setsid
global __os_sys_getsid
global __os_sys_chroot
global __os_sys_utimensat
global __os_sys_symlinkat
global __os_sys_linkat
global __os_sys_renameat
global __os_sys_mkdirat
global __os_sys_unlinkat
global __os_sys_fstatat
global __os_sys_openat
global __os_sys_exit
global __os_sys_yield
global __os_sys_waitpid
global __os_sys_waitpid_nonblock
global __os_sys_waitpid_posix
global __os_sys_terminate_child
global __os_sys_sync
global __os_sys_fsync
global __os_sys_fork
global __os_sys_execve
global __os_sys_reboot
global __os_sys_clock_gettime
global __os_sys_clock_getmonotonic
global __os_sys_clock_settime
global __os_sys_getrandom
global __os_sys_pipe
global __os_sys_poll
global __os_sys_socket
global __os_sys_socket_bind
global __os_sys_socket_listen
global __os_sys_socket_connect
global __os_sys_socket_accept
global __os_sys_socket_sendto
global __os_sys_socket_recvfrom
global __os_sys_socket_shutdown
global __os_sys_socket_name
global __os_sys_socket_option
global __os_sys_fstat
global __os_sys_brk
global __os_sys_mmap
global __os_sys_munmap
global __os_sys_fcntl
global __os_sys_flock
global __os_sys_sigprocmask
global __os_sys_uuid_config
global __os_sys_usb_scan
global __os_sys_usb_unplug
global __os_sys_tty_getattr
global __os_sys_tty_setattr
global __os_sys_tty_getsize
global __os_sys_tty_setsize
global __os_sys_pty_getindex
global __os_sys_net_ping
global __os_sys_udp_open
global __os_sys_udp_open_ex
global __os_sys_udp_sendto
global __os_sys_udp_path_mtu
global __os_sys_udp_recvfrom
global __os_sys_net_get_info
global __os_sys_net_set_config
global __os_sys_net_if_get
global __os_sys_net_if_replace
global __os_sys_net_route_query
global __os_sys_udp_open_bound
global __os_sys_tcp_connect_bound
global __os_sys_tcp_listen_bound
global __os_sys_net_probe_address_if
global __os_sys_net_probe_address
global __os_sys_sleep_ms
global __os_sys_sleep_ns
global __os_sys_timer_create
global __os_sys_timer_settime
global __os_sys_timer_gettime
global __os_sys_timer_delete
global __os_sys_timer_getoverrun
global __os_sys_setitimer
global __os_sys_getitimer
global __os_sys_timer_test
global __os_sys_timer_lazy_test
global __os_sys_wait_test
global __os_sys_wait_wake
global __os_sys_tcp_connect
global __os_sys_tcp_send
global __os_sys_tcp_recv
global __os_sys_tcp_close
global __os_sys_tcp_set_failure_timeout
global __os_sys_tcp_get_status
global __os_sys_tcp_shutdown_write
global __os_sys_tcp_set_nodelay
global __os_sys_tcp_send_urgent
global __os_sys_tcp_listen
global __os_sys_tcp_accept
global __os_sys_net_get_error
global __os_sys_signal
global __os_sys_signal_get
global __os_sys_kill
global __os_sys_getpid
global __os_sys_getppid
global __os_sys_getpgrp
global __os_sys_setpgid
global __os_sys_tcgetpgrp
global __os_sys_tcsetpgrp

section .text
    bits 64
    __os_sys_poll:
        mov eax,OS_SYS_POLL
        int 0x80
        ret

    __os_sys_socket:
        mov eax,OS_SYS_SOCKET
        int 0x80
        ret
    __os_sys_socket_bind:
        mov eax,OS_SYS_SOCKET_BIND
        int 0x80
        ret
    __os_sys_socket_listen:
        mov eax,OS_SYS_SOCKET_LISTEN
        int 0x80
        ret
    __os_sys_socket_connect:
        mov eax,OS_SYS_SOCKET_CONNECT
        int 0x80
        ret
    __os_sys_socket_accept:
        mov eax,OS_SYS_SOCKET_ACCEPT
        int 0x80
        ret
    __os_sys_socket_sendto:
        mov eax,OS_SYS_SOCKET_SENDTO
        int 0x80
        ret
    __os_sys_socket_recvfrom:
        mov eax,OS_SYS_SOCKET_RECVFROM
        int 0x80
        ret
    __os_sys_socket_shutdown:
        mov eax,OS_SYS_SOCKET_SHUTDOWN
        int 0x80
        ret
    __os_sys_socket_name:
        mov eax,OS_SYS_SOCKET_NAME
        int 0x80
        ret
    __os_sys_socket_option:
        mov eax,OS_SYS_SOCKET_OPTION
        int 0x80
        ret
    __os_sys_signal:
        lea rdx,[rel .signal_trampoline]
        mov eax,OS_SYS_SIGNAL_ACTION
        int 0x80
        ret
    .signal_trampoline:
        mov eax,OS_SYS_SIGRETURN
        int 0x80
        ud2

    __os_sys_signal_get:
        xor esi,esi
        xor edx,edx
        mov eax,OS_SYS_SIGNAL_ACTION
        int 0x80
        ret

    __os_sys_kill:
        mov eax,OS_SYS_KILL
        int 0x80
        ret

    __os_sys_getpid:
        mov eax,OS_SYS_GETPID
        int 0x80
        ret

    __os_sys_getppid:
        mov eax,OS_SYS_GETPPID
        int 0x80
        ret

    __os_sys_getpgrp:
        mov eax,OS_SYS_GETPGRP
        int 0x80
        ret

    __os_sys_setpgid:
        mov eax,OS_SYS_SETPGID
        int 0x80
        ret

    __os_sys_tcgetpgrp:
        mov eax,OS_SYS_TTY_GETPGRP
        int 0x80
        ret

    __os_sys_tcsetpgrp:
        mov eax,OS_SYS_TTY_SETPGRP
        int 0x80
        ret

    __os_sys_time:
        mov rax,OS_SYS_TIME
        int 0x80
        ret

    __os_sys_open:
        mov rax,OS_SYS_OPEN
        int 0x80
        ret

    __os_sys_read:
        mov rax,OS_SYS_READ
        int 0x80
        ret

    __os_sys_write:
        mov rax,OS_SYS_WRITE
        int 0x80
        ret

    __os_sys_close:
        mov rax,OS_SYS_CLOSE
        int 0x80
        ret

    __os_sys_lseek:
        mov rax,OS_SYS_LSEEK
        int 0x80
        ret

    __os_sys_mkdir:
        mov rax,OS_SYS_MKDIR
        int 0x80
        ret

    __os_sys_rmdir:
        mov rax,OS_SYS_RMDIR
        int 0x80
        ret

    __os_sys_unlink:
        mov rax,OS_SYS_UNLINK
        int 0x80
        ret

    __os_sys_chdir:
        mov rax,OS_SYS_CHDIR
        int 0x80
        ret

    __os_sys_ftruncate:
        mov rax,OS_SYS_FTRUNCATE
        int 0x80
        ret

    __os_sys_truncate:
        mov rax,OS_SYS_TRUNCATE
        int 0x80
        ret

    __os_sys_rename:
        mov rax,OS_SYS_RENAME
        int 0x80
        ret

    __os_sys_dup:
        mov rax,OS_SYS_DUP
        int 0x80
        ret

    __os_sys_dup2:
        mov rax,OS_SYS_DUP2
        int 0x80
        ret

    __os_sys_getcwd:
        mov rax,OS_SYS_GETCWD
        int 0x80
        ret

    __os_sys_mount:
        mov rax,OS_SYS_MOUNT
        int 0x80
        ret

    __os_sys_umount:
        mov rax,OS_SYS_UMOUNT
        int 0x80
        ret

    __os_sys_reload_partition:
        mov rax,OS_SYS_RELOAD_PARTITION
        int 0x80
        ret

    __os_sys_getdents:
        mov rax,OS_SYS_GETDENTS
        int 0x80
        ret

    __os_sys_link:
        mov rax,OS_SYS_LINK
        int 0x80
        ret

    __os_sys_symlink:
        mov rax,OS_SYS_SYMLINK
        int 0x80
        ret

    __os_sys_readlink:
        mov rax,OS_SYS_READLINK
        int 0x80
        ret

    __os_sys_lstat:
        mov rax,OS_SYS_LSTAT
        int 0x80
        ret


    __os_sys_openat:
        mov rax,OS_SYS_OPENAT
        int 0x80
        ret

    __os_sys_fstatat:
        mov rax,OS_SYS_FSTATAT
        int 0x80
        ret

    __os_sys_unlinkat:
        mov rax,OS_SYS_UNLINKAT
        int 0x80
        ret

    __os_sys_mkdirat:
        mov rax,OS_SYS_MKDIRAT
        int 0x80
        ret

    __os_sys_renameat:
        mov rax,OS_SYS_RENAMEAT
        int 0x80
        ret

    __os_sys_faccessat:
        mov rax,OS_SYS_FACCESSAT
        int 0x80
        ret


    __os_sys_linkat:
        mov rax,OS_SYS_LINKAT
        int 0x80
        ret

    __os_sys_symlinkat:
        mov rax,OS_SYS_SYMLINKAT
        int 0x80
        ret

    __os_sys_readlinkat:
        mov rax,OS_SYS_READLINKAT
        int 0x80
        ret

    __os_sys_fchmod:
        mov rax,OS_SYS_FCHMOD
        int 0x80
        ret


    __os_sys_utimensat:
        mov rax,OS_SYS_UTIMENSAT
        int 0x80
        ret

    __os_sys_futimens:
        mov rax,OS_SYS_FUTIMENS
        int 0x80
        ret

    __os_sys_get_cpu_time:
        mov rax,OS_SYS_GET_CPU_TIME
        int 0x80
        ret

    __os_sys_mknodat:
        mov rax,OS_SYS_MKNODAT
        int 0x80
        ret

    __os_sys_fchmodat:
        mov rax,OS_SYS_FCHMODAT
        int 0x80
        ret

    __os_sys_setsid:
        mov rax,OS_SYS_SETSID
        int 0x80
        ret

    __os_sys_getsid:
        mov rax,OS_SYS_GETSID
        int 0x80
        ret

    __os_sys_chroot:
        mov rax,OS_SYS_CHROOT
        int 0x80
        ret

    __os_sys_exit:
        mov rax,OS_SYS_EXIT
        int 0x80
        ret
    
    __os_sys_yield:
        mov rax,OS_SYS_YIELD
        int 0x80
        ret
    
    __os_sys_waitpid:
        mov rax,OS_SYS_WAITPID
        int 0x80
        ret

    __os_sys_waitpid_nonblock:
        mov rax,OS_SYS_WAITPID_NONBLOCK
        int 0x80
        ret

    __os_sys_waitpid_posix:
        mov rax,OS_SYS_WAITPID_POSIX
        int 0x80
        ret

    __os_sys_terminate_child:
        mov rax,OS_SYS_TERMINATE_CHILD
        int 0x80
        ret

    __os_sys_tcp_listen:
        mov rax,OS_SYS_TCP_LISTEN
        int 0x80
        ret

    __os_sys_tcp_accept:
        mov rax,OS_SYS_TCP_ACCEPT
        int 0x80
        ret

    __os_sys_sync:
        mov rax,OS_SYS_SYNC
        int 0x80
        ret

    __os_sys_fsync:
        mov rax,OS_SYS_FSYNC
        int 0x80
        ret
    
    __os_sys_fork:
        mov rax,OS_SYS_FORK
        int 0x80
        ret
    
    __os_sys_execve:
        mov rax,OS_SYS_EXECVE
        int 0x80
        ret

    __os_sys_reboot:
        mov rax,OS_SYS_REBOOT
        int 0x80
        ret

    __os_sys_clock_gettime:
        mov rax,OS_SYS_CLOCK_GETTIME
        int 0x80
        ret

    __os_sys_clock_getmonotonic:
        mov rax,OS_SYS_CLOCK_GETMONOTONIC
        int 0x80
        ret

    __os_sys_clock_settime:
        mov rax,OS_SYS_CLOCK_SETTIME
        int 0x80
        ret

    __os_sys_getrandom:
        mov rax,OS_SYS_GETRANDOM
        int 0x80
        ret
    
    __os_sys_pipe:
        mov rax,OS_SYS_PIPE
        int 0x80
        ret
    
    __os_sys_fstat:
        mov rax,OS_SYS_FSTAT
        int 0x80
        ret

    __os_sys_brk:
        mov rax,OS_SYS_BRK
        int 0x80
        ret

    __os_sys_mmap:
        mov rax,OS_SYS_MMAP
        int 0x80
        ret

    __os_sys_munmap:
        mov rax,OS_SYS_MUNMAP
        int 0x80
        ret

    __os_sys_fcntl:
        mov rax,OS_SYS_FCNTL
        int 0x80
        ret

    __os_sys_flock:
        mov rax,OS_SYS_FLOCK
        int 0x80
        ret

    __os_sys_sigprocmask:
        mov rax,OS_SYS_SIGPROCMASK
        int 0x80
        ret

    __os_sys_uuid_config:
        mov rax,OS_SYS_UUID_CONFIG
        int 0x80
        ret

    __os_sys_usb_scan:
        mov rax,OS_SYS_USB_SCAN
        int 0x80
        ret

    __os_sys_usb_unplug:
        mov rax,OS_SYS_USB_UNPLUG
        int 0x80
        ret

    __os_sys_tty_getattr:
        mov rax,OS_SYS_TTY_GETATTR
        int 0x80
        ret

    __os_sys_tty_setattr:
        mov rax,OS_SYS_TTY_SETATTR
        int 0x80
        ret

    __os_sys_tty_getsize:
        mov rax,OS_SYS_TTY_GETSIZE
        int 0x80
        ret

    __os_sys_tty_setsize:
        mov rax,OS_SYS_TTY_SETSIZE
        int 0x80
        ret

    __os_sys_pty_getindex:
        mov rax,OS_SYS_PTY_GETINDEX
        int 0x80
        ret

    __os_sys_net_ping:
        mov rax,OS_SYS_NET_PING
        int 0x80
        ret

    __os_sys_udp_open:
        mov rax,OS_SYS_UDP_OPEN
        int 0x80
        ret

    __os_sys_udp_open_ex:
        mov rax,OS_SYS_UDP_OPEN_EX
        int 0x80
        ret

    __os_sys_udp_sendto:
        mov rax,OS_SYS_UDP_SENDTO
        int 0x80
        ret

    __os_sys_udp_path_mtu:
        mov rax,OS_SYS_UDP_PATH_MTU
        int 0x80
        ret

    __os_sys_udp_recvfrom:
        mov rax,OS_SYS_UDP_RECVFROM
        int 0x80
        ret

    __os_sys_net_get_info:
        mov rax,OS_SYS_NET_GET_INFO
        int 0x80
        ret

    __os_sys_net_set_config:
        mov rax,OS_SYS_NET_SET_CONFIG
        int 0x80
        ret

    __os_sys_net_if_get:
        mov rax,OS_SYS_NET_IF_GET
        int 0x80
        ret

    __os_sys_net_if_replace:
        mov rax,OS_SYS_NET_IF_REPLACE
        int 0x80
        ret

    __os_sys_net_route_query:
        mov rax,OS_SYS_NET_ROUTE_QUERY
        int 0x80
        ret

    __os_sys_udp_open_bound:
        mov rax,OS_SYS_UDP_OPEN_BOUND
        int 0x80
        ret

    __os_sys_tcp_connect_bound:
        mov rax,OS_SYS_TCP_CONNECT_BOUND
        int 0x80
        ret

    __os_sys_tcp_listen_bound:
        mov rax,OS_SYS_TCP_LISTEN_BOUND
        int 0x80
        ret

    __os_sys_net_probe_address_if:
        mov rax,OS_SYS_NET_PROBE_ADDRESS_IF
        int 0x80
        ret

    __os_sys_net_probe_address:
        mov rax,OS_SYS_NET_PROBE_ADDRESS
        int 0x80
        ret

    __os_sys_sleep_ms:
        mov rax,OS_SYS_SLEEP_MS
        int 0x80
        ret

    __os_sys_sleep_ns:
        mov rax,OS_SYS_SLEEP_NS
        int 0x80
        ret

    __os_sys_tcp_connect:
        mov rax,OS_SYS_TCP_CONNECT
        int 0x80
        ret

    __os_sys_tcp_send:
        mov rax,OS_SYS_TCP_SEND
        int 0x80
        ret

    __os_sys_tcp_recv:
        mov rax,OS_SYS_TCP_RECV
        int 0x80
        ret

    __os_sys_tcp_close:
        mov rax,OS_SYS_TCP_CLOSE
        int 0x80
        ret

    __os_sys_net_get_error:
        mov rax,OS_SYS_NET_GET_ERROR
        int 0x80
        ret

    __os_sys_tcp_set_failure_timeout:
        mov rax,OS_SYS_TCP_SET_FAILURE_TIMEOUT
        int 0x80
        ret

    __os_sys_tcp_get_status:
        mov rax,OS_SYS_TCP_GET_STATUS
        int 0x80
        ret

    __os_sys_tcp_shutdown_write:
        mov rax,OS_SYS_TCP_SHUTDOWN_WRITE
        int 0x80
        ret

    __os_sys_tcp_set_nodelay:
        mov rax,OS_SYS_TCP_SET_NODELAY
        int 0x80
        ret

    __os_sys_tcp_send_urgent:
        mov rax,OS_SYS_TCP_SEND_URGENT
        int 0x80
        ret

    __os_sys_timer_create:
        mov eax,OS_SYS_TIMER_CREATE
        int 0x80
        ret

    __os_sys_timer_settime:
        mov eax,OS_SYS_TIMER_SETTIME
        int 0x80
        ret

    __os_sys_timer_gettime:
        mov eax,OS_SYS_TIMER_GETTIME
        int 0x80
        ret

    __os_sys_timer_delete:
        mov eax,OS_SYS_TIMER_DELETE
        int 0x80
        ret

    __os_sys_timer_getoverrun:
        mov eax,OS_SYS_TIMER_GETOVERRUN
        int 0x80
        ret

    __os_sys_setitimer:
        mov eax,OS_SYS_SETITIMER
        int 0x80
        ret

    __os_sys_getitimer:
        mov eax,OS_SYS_GETITIMER
        int 0x80
        ret

    __os_sys_timer_test:
        mov rax,OS_SYS_TIMER_TEST
        int 0x80
        ret

    __os_sys_timer_lazy_test:
        mov rax,OS_SYS_TIMER_LAZY_TEST
        int 0x80
        ret

    __os_sys_wait_test:
        mov rax,OS_SYS_WAIT_TEST
        int 0x80
        ret

    __os_sys_wait_wake:
        mov rax,OS_SYS_WAIT_WAKE
        int 0x80
        ret
