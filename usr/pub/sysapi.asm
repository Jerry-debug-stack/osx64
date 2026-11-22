%include "abi.inc"

global time
global open
global read
global write
global close
global lseek
global mkdir
global rmdir
global unlink
global chdir
global ftruncate
global truncate
global rename
global dup
global dup2
global getcwd
global mount
global umount
global reload_partition
global getdent
global exit
global yield
global waitpid
global waitpid_nonblock
global terminate_child
global sync
global fork
global execve
global reboot
global clock_gettime
global clock_getmonotonic
global clock_settime
global getrandom
global pipe
global fstat
global uuid_config
global usb_scan
global usb_unplug
global tty_getattr
global tty_setattr
global tty_getsize
global pty_getindex
global net_ping
global udp_open
global udp_open_ex
global udp_sendto
global udp_path_mtu
global udp_recvfrom
global net_get_info
global net_set_config
global net_probe_address
global sleep_ms
global tcp_connect
global tcp_send
global tcp_recv
global tcp_close
global tcp_set_failure_timeout
global tcp_get_status
global tcp_shutdown_write
global tcp_set_nodelay
global tcp_send_urgent
global tcp_listen
global tcp_accept
global net_get_error
global signal
global kill
global getpid
global getppid
global getpgrp
global setpgid
global tcgetpgrp
global tcsetpgrp

section .text
    bits 64
    signal:
        lea rdx,[rel .signal_trampoline]
        mov eax,OS_SYS_SIGNAL_ACTION
        int 0x80
        ret
    .signal_trampoline:
        mov eax,OS_SYS_SIGRETURN
        int 0x80
        ud2

    kill:
        mov eax,OS_SYS_KILL
        int 0x80
        ret

    getpid:
        mov eax,OS_SYS_GETPID
        int 0x80
        ret

    getppid:
        mov eax,OS_SYS_GETPPID
        int 0x80
        ret

    getpgrp:
        mov eax,OS_SYS_GETPGRP
        int 0x80
        ret

    setpgid:
        mov eax,OS_SYS_SETPGID
        int 0x80
        ret

    tcgetpgrp:
        mov eax,OS_SYS_TTY_GETPGRP
        int 0x80
        ret

    tcsetpgrp:
        mov eax,OS_SYS_TTY_SETPGRP
        int 0x80
        ret

    time:
        mov rax,OS_SYS_TIME
        int 0x80
        ret

    open:
        mov rax,OS_SYS_OPEN
        int 0x80
        ret

    read:
        mov rax,OS_SYS_READ
        int 0x80
        ret

    write:
        mov rax,OS_SYS_WRITE
        int 0x80
        ret

    close:
        mov rax,OS_SYS_CLOSE
        int 0x80
        ret

    lseek:
        mov rax,OS_SYS_LSEEK
        int 0x80
        ret

    mkdir:
        mov rax,OS_SYS_MKDIR
        int 0x80
        ret

    rmdir:
        mov rax,OS_SYS_RMDIR
        int 0x80
        ret

    unlink:
        mov rax,OS_SYS_UNLINK
        int 0x80
        ret

    chdir:
        mov rax,OS_SYS_CHDIR
        int 0x80
        ret

    ftruncate:
        mov rax,OS_SYS_FTRUNCATE
        int 0x80
        ret

    truncate:
        mov rax,OS_SYS_TRUNCATE
        int 0x80
        ret

    rename:
        mov rax,OS_SYS_RENAME
        int 0x80
        ret

    dup:
        mov rax,OS_SYS_DUP
        int 0x80
        ret

    dup2:
        mov rax,OS_SYS_DUP2
        int 0x80
        ret

    getcwd:
        mov rax,OS_SYS_GETCWD
        int 0x80
        ret

    mount:
        mov rax,OS_SYS_MOUNT
        int 0x80
        ret

    umount:
        mov rax,OS_SYS_UMOUNT
        int 0x80
        ret

    reload_partition:
        mov rax,OS_SYS_RELOAD_PARTITION
        int 0x80
        ret

    getdent:
        mov rax,OS_SYS_GETDENT
        int 0x80
        ret

    exit:
        mov rax,OS_SYS_EXIT
        int 0x80
        ret
    
    yield:
        mov rax,OS_SYS_YIELD
        int 0x80
        ret
    
    waitpid:
        mov rax,OS_SYS_WAITPID
        int 0x80
        ret

    waitpid_nonblock:
        mov rax,OS_SYS_WAITPID_NONBLOCK
        int 0x80
        ret

    terminate_child:
        mov rax,OS_SYS_TERMINATE_CHILD
        int 0x80
        ret

    tcp_listen:
        mov rax,OS_SYS_TCP_LISTEN
        int 0x80
        ret

    tcp_accept:
        mov rax,OS_SYS_TCP_ACCEPT
        int 0x80
        ret

    sync:
        mov rax,OS_SYS_SYNC
        int 0x80
        ret
    
    fork:
        mov rax,OS_SYS_FORK
        int 0x80
        ret
    
    execve:
        mov rax,OS_SYS_EXECVE
        int 0x80
        ret

    reboot:
        mov rax,OS_SYS_REBOOT
        int 0x80
        ret

    clock_gettime:
        mov rax,OS_SYS_CLOCK_GETTIME
        int 0x80
        ret

    clock_getmonotonic:
        mov rax,OS_SYS_CLOCK_GETMONOTONIC
        int 0x80
        ret

    clock_settime:
        mov rax,OS_SYS_CLOCK_SETTIME
        int 0x80
        ret

    getrandom:
        mov rax,OS_SYS_GETRANDOM
        int 0x80
        ret
    
    pipe:
        mov rax,OS_SYS_PIPE
        int 0x80
        ret
    
    fstat:
        mov rax,OS_SYS_FSTAT
        int 0x80
        ret

    uuid_config:
        mov rax,OS_SYS_UUID_CONFIG
        int 0x80
        ret

    usb_scan:
        mov rax,OS_SYS_USB_SCAN
        int 0x80
        ret

    usb_unplug:
        mov rax,OS_SYS_USB_UNPLUG
        int 0x80
        ret

    tty_getattr:
        mov rax,OS_SYS_TTY_GETATTR
        int 0x80
        ret

    tty_setattr:
        mov rax,OS_SYS_TTY_SETATTR
        int 0x80
        ret

    tty_getsize:
        mov rax,OS_SYS_TTY_GETSIZE
        int 0x80
        ret

    pty_getindex:
        mov rax,OS_SYS_PTY_GETINDEX
        int 0x80
        ret

    net_ping:
        mov rax,OS_SYS_NET_PING
        int 0x80
        ret

    udp_open:
        mov rax,OS_SYS_UDP_OPEN
        int 0x80
        ret

    udp_open_ex:
        mov rax,OS_SYS_UDP_OPEN_EX
        int 0x80
        ret

    udp_sendto:
        mov rax,OS_SYS_UDP_SENDTO
        int 0x80
        ret

    udp_path_mtu:
        mov rax,OS_SYS_UDP_PATH_MTU
        int 0x80
        ret

    udp_recvfrom:
        mov rax,OS_SYS_UDP_RECVFROM
        int 0x80
        ret

    net_get_info:
        mov rax,OS_SYS_NET_GET_INFO
        int 0x80
        ret

    net_set_config:
        mov rax,OS_SYS_NET_SET_CONFIG
        int 0x80
        ret

    net_probe_address:
        mov rax,OS_SYS_NET_PROBE_ADDRESS
        int 0x80
        ret

    sleep_ms:
        mov rax,OS_SYS_SLEEP_MS
        int 0x80
        ret

    tcp_connect:
        mov rax,OS_SYS_TCP_CONNECT
        int 0x80
        ret

    tcp_send:
        mov rax,OS_SYS_TCP_SEND
        int 0x80
        ret

    tcp_recv:
        mov rax,OS_SYS_TCP_RECV
        int 0x80
        ret

    tcp_close:
        mov rax,OS_SYS_TCP_CLOSE
        int 0x80
        ret

    net_get_error:
        mov rax,OS_SYS_NET_GET_ERROR
        int 0x80
        ret

    tcp_set_failure_timeout:
        mov rax,OS_SYS_TCP_SET_FAILURE_TIMEOUT
        int 0x80
        ret

    tcp_get_status:
        mov rax,OS_SYS_TCP_GET_STATUS
        int 0x80
        ret

    tcp_shutdown_write:
        mov rax,OS_SYS_TCP_SHUTDOWN_WRITE
        int 0x80
        ret

    tcp_set_nodelay:
        mov rax,OS_SYS_TCP_SET_NODELAY
        int 0x80
        ret

    tcp_send_urgent:
        mov rax,OS_SYS_TCP_SEND_URGENT
        int 0x80
        ret
